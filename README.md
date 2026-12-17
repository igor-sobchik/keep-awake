# KeepAwake

A Windows tray app that keeps the PC awake on demand, with a CLI and an MCP server so AI coding agents (Claude Code, Codex, Cursor and others) can keep it awake while their long-running work runs. Written in C++ (Win32 + GDI+), no runtime dependencies. Windows 10 (1607) or newer.

## Install

1. Build it (see [Build](#build)), or put `KeepAwake.exe` and `keepawake-cli.exe` in one folder of your choice, `<install-dir>\bin` below.
2. Register the MCP server with your agent (see [MCP and session leases](#mcp-and-session-leases)).
3. Optionally add the global instruction and the Stop hook from [`LLM-PROMPT.md`](LLM-PROMPT.md).

The CLI starts the tray app when it is needed; you can also start `KeepAwake.exe` yourself and turn on "Start with Windows".

- **Off by default** at every start. When off, the app holds no power request, so Windows sleeps and turns the screen off as usual. Nothing is forced.
- **On** uses `SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED [| ES_DISPLAY_REQUIRED])`.
- The tray icon is an outline coffee cup when off, and a filled cup with steam when on. It follows the light or dark taskbar.

## Tray menu

| Item | What it does |
|---|---|
| (status line) | Off, on until turned off, or time left and the end time |
| Keep awake forever | On until turned off. Click again to turn it off. A left click on the icon does nothing, so an accidental click can't keep the PC awake. |
| Keep awake for ▸ | 15 min, 30 min, 1 h, 1 h 30 min, 2 h, 3 h, 4 h or 5 h. When the time is up it turns off by itself. |
| Keep screen on | Also stops the screen from turning off or locking when idle. On by default; the choice is remembered. |
| Start with Windows | Adds or removes `HKCU\...\Run\KeepAwake`. The app always starts in the off state. |
| Exit | Releases the request and quits |

## CLI

```
bin\keepawake-cli.exe status
bin\keepawake-cli.exe on [minutes] [--screen on|off]    minutes 1..300; leave it out to stay on until turned off
bin\keepawake-cli.exe off
bin\keepawake-cli.exe quit
```

`on` starts the tray app if it isn't running. The app is started through `explorer.exe`, so it runs as a normal desktop process even when the CLI is spawned from the packaged Claude app. Set `KEEPAWAKE_DIRECT_LAUNCH=1` to start it directly instead.

## MCP and session leases

`keepawake-cli.exe mcp` is a stdio MCP server with three tools:

- `keep_awake_on` takes `key`, `reason`, `minutes` (optional, 1-300) and `keep_screen_on` (optional, for that hold only).
- `keep_awake_off` takes `key` or `all`.
- `keep_awake_status`

The MCP tools don't flip the manual switch. They take a **lease** for the session, made of named **holds** (one per key, so parallel subagents don't release each other's work). The PC is kept awake while the manual switch is on **or** at least one lease is held. The tray menu lists each hold and offers "Release Claude sessions".

How agents avoid fighting:

- The display is kept on if your manual switch wants it (the "Keep screen on" setting) or any hold does. An agent's `keep_screen_on` changes only its own hold, never the saved setting.
- CLI/pipe `on` never shortens a period already set: it keeps whichever lasts longer and says so in `note`. The tray menu still sets exactly what you click.
- The Stop hook matches only leases owned by its own session's `claude.exe`.

A lease is dropped when any of these happens:

- its last hold is released with `keep_awake_off`, or runs out its `minutes` bound;
- the MCP server's pipe connection closes, because the process exited or crashed;
- the owner process exits (the nearest `claude.exe` ancestor of the MCP server, or else its parent; `KEEPAWAKE_OWNER_PID` overrides it).

`keepawake-cli.exe hook-stop` is a Claude Code Stop hook. If the session ending its turn still holds a lease, it blocks once and asks Claude to release the lease, or to keep it while background work runs.

- Install it as a Stop hook in `~/.claude/settings.json` and add the matching global instruction to `~/.claude/CLAUDE.md`; both are in [`LLM-PROMPT.md`](LLM-PROMPT.md).
- `LLM-PROMPT.md` is also the hand-off text for other LLMs and agent hosts.

Tests: `pwsh -File tests\lease-test.ps1` (34 checks). It drives the running tray app, so it turns your manual switch off. One check reads the system-wide "display required" flag and fails while another process (or another KeepAwake instance) keeps the screen on. It covers:

- taking and releasing a lease, a killed MCP process, a killed owner and closed stdin;
- independence from the manual switch;
- keyed holds and per-hold screen;
- `on` never shortening a period;
- the hook's ownership matching.

`build.cmd` renames a `keepawake-cli.exe` that a running MCP client has locked, so the rebuild still works.

To register it with Claude Code (user scope):

```
claude mcp add -s user keepawake -- "<install-dir>\bin\keepawake-cli.exe" mcp
```

Other clients use the same command line: `"<path>\keepawake-cli.exe" mcp`.

## Build

`build.cmd` needs Visual Studio 2022 Build Tools (MSVC) or newer. It:

1. quits a running app,
2. builds `build\icongen.exe`, which writes `res\keepawake.ico` and `build\icons-preview.png`,
3. builds `bin\KeepAwake.exe` and `bin\keepawake-cli.exe` with the static CRT.

## How it works

- `KeepAwake.exe` serves a named pipe, `\\.\pipe\KeepAwake-<user>`, to local clients of the same Windows user only (the pipe's DACL allows just that user, and the CLI refuses a pipe served by another user's process), one command per message: `status`, `on [min] [screen=on|off]`, `off`, `screen on|off` or `quit`. Each reply is a JSON object. `KEEPAWAKE_PIPE` overrides the pipe name.
- Pipe commands are run on the UI thread, because the execution state belongs to the thread that set it.
- One instance per user. The setting is stored in `HKCU\Software\KeepAwake\KeepScreenOn`.

## License

[MIT](LICENSE)
