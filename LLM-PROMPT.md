# KeepAwake: instructions for an AI agent

You can use **KeepAwake** on this Windows PC: a small tray app that stops Windows from sleeping, or from turning the screen off, while long-running work is in progress. Use it so that your long jobs are not stalled by the PC going idle. Windows turns the screen off after about 30 minutes without user input, and may then lock or sleep.

## What is installed

`<install-dir>` below is the folder where KeepAwake was built or unpacked. Replace it with the real path before you hand this text to an agent.

| Path | What it is |
|---|---|
| `<install-dir>\bin\KeepAwake.exe` | Tray app with a coffee-cup icon (outline = off, filled with steam = on). Off by default. |
| `<install-dir>\bin\keepawake-cli.exe` | CLI, MCP server (`mcp`) and Claude Code Stop hook (`hook-stop`) |

The CLI starts the tray app itself when it's needed. You never have to start it by hand.

## How it decides to keep the PC awake

The PC is kept awake while **either** of these holds:

1. **The user's manual switch is on.** The user sets it from the tray menu: "Keep awake forever", or "Keep awake for" 15 min to 5 h.
2. **At least one agent session holds a lease** through the MCP tools. A lease holds one or more named *holds*, one per piece of work, so parallel subagents don't release each other's.

When neither holds, the app holds no power request and Windows behaves normally. Nothing is forced, and the PC doesn't sleep right away.

A lease is tied to your session, so it cleans up after itself like RAII. It is released when:

- you release its last hold with `keep_awake_off`, or a hold's optional `minutes` bound runs out,
- your MCP server process exits or crashes,
- your agent process exits (the nearest `claude.exe` ancestor of the MCP server, or else its parent process), or
- the user clicks "Release Claude sessions" in the tray.

## MCP tools (preferred)

The server is `keepawake`, a stdio server started as `"<install-dir>\bin\keepawake-cli.exe" mcp`.

| Tool | Arguments | Effect |
|---|---|---|
| `keep_awake_on` | `key` (string, optional; names this piece of work, default = main task); `reason` (string, shown in the tray, recommended); `minutes` (integer 1-300, optional upper bound); `keep_screen_on` (boolean, optional; for this hold only, default = the user's setting) | Sets or replaces the hold `key` in this session's lease |
| `keep_awake_off` | `key` (optional), `all` (boolean, optional) | Releases that hold, or every hold with `all`. The session's lease ends with its last hold. It never touches the user's manual switch or other sessions. |
| `keep_awake_status` | none | JSON with `active`, `screenKeptOn`, `thisSession.holds[]`, `leases[]`, `manual.mode`, `keepScreenOn` (the user's setting), and the time left for timed holds |

### Registering the MCP server

- **Hermes Agent:**
  ```
  printf 'y\n' | hermes mcp add keepawake --command "<install-dir>/bin/keepawake-cli.exe" --args mcp
  ```
  `--args` must come last, and the "Enable all 3 tools?" prompt needs stdin (the `printf` feeds it) or the save is cancelled. The tools are `mcp_keepawake_keep_awake_on` and siblings in new sessions.
- **Claude Code:**
  ```
  claude mcp add -s user keepawake -- "<install-dir>\bin\keepawake-cli.exe" mcp
  ```
- **Claude Desktop** (`claude_desktop_config.json`), and most JSON-configured clients such as Cursor, Windsurf and Cline:
  ```json
  { "mcpServers": { "keepawake": { "command": "<install-dir>\\bin\\keepawake-cli.exe", "args": ["mcp"] } } }
  ```
- **OpenAI Codex CLI** (`~/.codex/config.toml`):
  ```toml
  [mcp_servers.keepawake]
  command = '<install-dir>\bin\keepawake-cli.exe'
  args = ["mcp"]
  ```

## Fallback without MCP: the CLI

```
keepawake-cli.exe status
keepawake-cli.exe on [minutes] [--screen on|off]    the user's manual switch (1-300 minutes; omit to stay on until turned off)
keepawake-cli.exe off                               turns the manual switch off (session leases stay)
keepawake-cli.exe quit                              closes the tray app
```

The CLI drives the **user's manual switch**. It is not a session lease, so it doesn't release itself if you crash. If you must use it:

- Always pass `<minutes>` as an upper bound; never leave it out, which keeps the switch on until something turns it off. `on` never shortens a period that is already set: it keeps whichever lasts longer, and the reply says so in `note`.
- Run `off` when you finish. `off` only touches the manual switch — leases you or another session hold through the MCP tools stay held.
- Don't run `off` if `status` showed that the switch was already on before you started (the user turned it on).

Three more limits:

- The lease's owner is the nearest `claude.exe` ancestor of the MCP server, else its parent process. A host that wraps the server in something else (a relay, a sandbox shim) should set `KEEPAWAKE_OWNER_PID` in the server's environment, so the lease dies with the right process.
- The app is per Windows user. A sandboxed shell that runs commands as a different Windows account (some Codex sandbox modes do) can't reach it. MCP servers started by the agent host normally run as the real user.
- Every reply is a single JSON object.

## Global instruction to add for the agent

Put the following in the agent's global, always-loaded instructions:

- Claude Code: `~/.claude/CLAUDE.md`
- Codex: `~/.codex/AGENTS.md`
- Hermes Agent: `$HERMES_HOME/SOUL.md` (always loaded as slot 1 of the system prompt; `~/.hermes/AGENTS.md` only loads when that directory is the working directory)
- Other tools: the equivalent "rules" or system-prompt file

```markdown
## Keep the PC awake during long-running work (KeepAwake MCP)

This Windows PC turns the screen off after about 30 minutes without user input and may then lock or sleep, which stalls or kills long jobs. The `keepawake` MCP server (tools `keep_awake_on`, `keep_awake_off`, `keep_awake_status`) prevents that for the duration of your work.

- **Turn it on** with `keep_awake_on` (pass a short `reason`) before starting anything that may take longer than about 20 minutes in total. That includes long builds, full test suites, e2e or UI autotest runs, large downloads or installs, waiting for CI, background tasks you will be notified about, and multi-step autonomous work the user leaves running. When unsure, turn it on; it costs nothing.
- **Optional bound:** if you know the work has a firm upper limit, pass `minutes` (max 300) as a safety bound. Otherwise omit it.
- **Turn it off** with `keep_awake_off` (same `key`) as soon as the long-running work is finished, succeeded or failed, before you give your final answer. Don't leave it on while you only wait for the user.
- **Keep it on across turns** only while background work you started is still running and will notify you. Release it when that work completes.
- **Parallel work:** each call sets a *hold* named by `key` (omit it for the main task). The same key replaces its hold; different keys are independent. If you are a subagent, or run parallel pieces of work, pass your own `key` (e.g. `"tests"`, `"build"`) and release that same key, so you don't release someone else's hold. `keep_awake_off` with `all: true` releases every hold of the session.
- **Sessions:** each session holds its own lease. `keep_awake_off` never overrides the user's own tray switch or other sessions. If the session ends or crashes, all its holds are released automatically.
- **Leave `keep_screen_on` out** unless the user asks. It then follows the user's setting. If you pass it, it applies only to your hold.
```

## Optional: end-of-turn reminder hook (Claude Code)

In Claude Code, add this Stop hook to `~/.claude/settings.json`:

```json
"hooks": {
  "Stop": [
    { "hooks": [ { "type": "command", "command": "\"<install-dir>/bin/keepawake-cli.exe\" hook-stop", "timeout": 10 } ] }
  ]
}
```

How it behaves:

- When a turn ends while that session still holds a lease (matched by the session's own `claude.exe`, not by sessions further up the process chain), the hook stops the turn **once**. It reminds the agent to call `keep_awake_off`, or to end the turn again if background work still needs the lease.
- It never blocks twice in a row.
- It does nothing if the app isn't running.

Agents in other hosts can get the same effect from their own end-of-task or stop hook, if the host has one. The command reads the hook's JSON from stdin, honours `stop_hook_active`, and prints `{"decision":"block","reason":...}` or nothing.

Also add this line to the global instruction when the hook is installed:

> If you end a turn while still holding it, a Stop hook reminds you once. Then either call `keep_awake_off`, or end the turn again if background work still needs it.

## Example flow

1. The user asks: "Run the full UI autotest suite and fix the failures."
2. `keep_awake_on {"reason": "full UI autotest suite + fixes"}`
3. Run the suite, fix, run again.
4. `keep_awake_off`
5. Report to the user.

Parallel subagents in one session:

- Subagent A runs `keep_awake_on {"key": "tests", "reason": "test suite"}`, then later `keep_awake_off {"key": "tests"}`.
- Subagent B runs `keep_awake_on {"key": "build", "reason": "release build"}`, then later `keep_awake_off {"key": "build"}`.
- The PC stays awake until both are released. At the very end the main agent may call `keep_awake_off {"all": true}`.
