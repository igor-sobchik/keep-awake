// keepawake-cli.exe - command line, MCP server and Claude Code hook for KeepAwake.exe.
//
//   keepawake-cli status
//   keepawake-cli on [minutes] [--screen on|off]   manual switch (minutes 1..300; none = until turned off)
//   keepawake-cli off                              manual switch off (session leases stay)
//   keepawake-cli quit                             closes the tray app
//   keepawake-cli mcp                              MCP server on stdin/stdout (session leases)
//   keepawake-cli hook-stop                        Claude Code Stop hook (reminds to release a lease)
//
// MCP tools take a LEASE for the session instead of flipping the manual switch. The lease is
// held on this process's pipe connection and tied to the owner process (the nearest claude.exe
// ancestor, else the parent), so it disappears if the session ends or crashes.
//
// The tray app is started through explorer.exe, so it runs as a normal desktop process even
// when this CLI was spawned from a packaged (MSIX) host such as the Claude desktop app.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <fcntl.h>
#include <io.h>
#include <cctype>
#include <cstdio>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <vector>
#include "common.h"
#include "json.h"

#pragma comment(lib, "user32.lib")

namespace {

const char* kNotRunning =
    "{\"ok\":true,\"running\":false,\"active\":false,\"leases\":[],\"thisSession\":{\"held\":false},"
    "\"summary\":\"KeepAwake is not running, so nothing keeps the PC awake (normal Windows behaviour).\"}";

std::string ErrorJson(const std::string& msg) { return "{\"ok\":false,\"error\":" + JQuote(msg) + "}"; }

// ---------- processes ----------

struct Proc {
    DWORD parent;
    std::wstring exe;
};

std::vector<std::pair<DWORD, Proc>> Snapshot() {
    std::vector<std::pair<DWORD, Proc>> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        out.push_back({pe.th32ProcessID, Proc{pe.th32ParentProcessID, pe.szExeFile}});
    CloseHandle(snap);
    return out;
}

// This process's ancestors, nearest first (stops at loops or missing parents).
std::vector<std::pair<DWORD, std::wstring>> Ancestors() {
    auto snap = Snapshot();
    auto find = [&](DWORD pid) -> const Proc* {
        for (auto& [id, p] : snap)
            if (id == pid) return &p;
        return nullptr;
    };
    std::vector<std::pair<DWORD, std::wstring>> chain;
    std::set<DWORD> seen;
    DWORD pid = GetCurrentProcessId();
    const Proc* me = find(pid);
    pid = me ? me->parent : 0;
    while (pid && !seen.count(pid)) {
        seen.insert(pid);
        const Proc* p = find(pid);
        if (!p) break;
        chain.push_back({pid, p->exe});
        pid = p->parent;
    }
    return chain;
}

// The session process a lease belongs to: KEEPAWAKE_OWNER_PID, else the nearest claude.exe
// ancestor, else the parent.
DWORD OwnerPid() {
    wchar_t buf[32];
    if (GetEnvironmentVariableW(L"KEEPAWAKE_OWNER_PID", buf, 32) > 0) return wcstoul(buf, nullptr, 10);
    auto chain = Ancestors();
    for (auto& [pid, exe] : chain)
        if (_wcsicmp(exe.c_str(), L"claude.exe") == 0) return pid;
    return chain.empty() ? 0 : chain[0].first;
}

// ---------- pipe ----------

// The pipe server must run as this Windows user: another user could create the pipe name
// before KeepAwake.exe starts.
bool ServerIsMine(HANDLE pipe) {
    ULONG pid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &pid)) return false;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return false;
    std::wstring sid = ProcessUserSid(proc);
    CloseHandle(proc);
    return !sid.empty() && sid == ProcessUserSid(GetCurrentProcess());
}

// Opens the app's pipe in message mode. On failure `error` is empty if the app is not running.
HANDLE OpenPipe(std::string& error) {
    const std::wstring name = PipeName();
    for (int i = 0; i < 20; ++i) {
        HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            if (!ServerIsMine(h)) {
                CloseHandle(h);
                error = "the KeepAwake pipe is served by a process of another user; not using it";
                return INVALID_HANDLE_VALUE;
            }
            DWORD mode = PIPE_READMODE_MESSAGE;
            SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
            return h;
        }
        if (GetLastError() != ERROR_PIPE_BUSY) return INVALID_HANDLE_VALUE;  // not running
        WaitNamedPipeW(name.c_str(), 500);
    }
    error = "KeepAwake.exe is busy";
    return INVALID_HANDLE_VALUE;
}

// Sends one message and reads the whole reply, however long.
bool Transact(HANDLE h, const std::string& cmd, std::string& reply) {
    reply.clear();
    char buf[4096];
    DWORD rd = 0;
    if (TransactNamedPipe(h, (void*)cmd.data(), (DWORD)cmd.size(), buf, sizeof(buf), &rd, nullptr)) {
        reply.assign(buf, rd);
        return true;
    }
    while (GetLastError() == ERROR_MORE_DATA) {
        reply.append(buf, rd);
        if (ReadFile(h, buf, sizeof(buf), &rd, nullptr)) {
            reply.append(buf, rd);
            return true;
        }
    }
    return false;
}

// One-shot request (CLI commands, hook). On failure `error` is empty if the app is not running.
bool Call(const std::string& cmd, std::string& reply, std::string& error) {
    HANDLE h = OpenPipe(error);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = Transact(h, cmd, reply);
    CloseHandle(h);
    if (!ok) error = "KeepAwake.exe did not answer";
    return ok;
}

bool AppRunning() {
    return WaitNamedPipeW(PipeName().c_str(), 1) || GetLastError() == ERROR_SEM_TIMEOUT;
}

std::wstring AppPath() {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)std::size(buf));
    std::wstring p(buf, n);
    return p.substr(0, p.find_last_of(L"\\/") + 1) + L"KeepAwake.exe";
}

bool StartApp(std::string& error) {
    std::wstring exe = AppPath();
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        error = "KeepAwake.exe not found next to keepawake-cli.exe";
        return false;
    }
    wchar_t direct[8];
    std::wstring cmdline;
    if (GetEnvironmentVariableW(L"KEEPAWAKE_DIRECT_LAUNCH", direct, 8) > 0) cmdline = L"\"" + exe + L"\"";
    else cmdline = L"explorer.exe \"" + exe + L"\"";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
        error = "could not start KeepAwake.exe (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    for (int i = 0; i < 100; ++i) {  // up to 10 s
        if (AppRunning()) return true;
        Sleep(100);
    }
    error = "KeepAwake.exe did not start within 10 seconds";
    return false;
}

// Runs a one-shot command. `launch` starts the app first if needed.
std::string Run(const std::string& cmd, bool launch) {
    std::string reply, err;
    if (Call(cmd, reply, err)) return reply;
    if (!err.empty()) return ErrorJson(err);
    if (!launch) return kNotRunning;
    if (!StartApp(err)) return ErrorJson(err);
    if (Call(cmd, reply, err)) return reply;
    return ErrorJson(err.empty() ? "KeepAwake.exe started but did not answer" : err);
}

// The MCP server's own connection; the lease lives and dies with it.
class Session {
public:
    ~Session() { close(); }

    // Sends a command on the session connection. Returns false if the app is not running
    // (and could not be started when `launch` is set).
    bool send(const std::string& cmd, bool launch, std::string& reply, std::string& error) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (h_ == INVALID_HANDLE_VALUE && !connect(launch, error)) return false;
            if (Transact(h_, cmd, reply)) return true;
            close();  // the app went away; reconnect once
        }
        error = "lost the connection to KeepAwake.exe";
        return false;
    }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;

    void close() {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }

    bool connect(bool launch, std::string& error) {
        h_ = OpenPipe(error);
        if (h_ != INVALID_HANDLE_VALUE) return true;
        if (!error.empty() || !launch) return false;
        if (!StartApp(error)) return false;
        h_ = OpenPipe(error);
        if (h_ != INVALID_HANDLE_VALUE) return true;
        if (error.empty()) error = "KeepAwake.exe started but the connection failed";
        return false;
    }
};

// ---------- MCP ----------

const char* kTools = R"JSON([
{"name":"keep_awake_on",
 "title":"Keep the PC awake",
 "description":"Keep this Windows PC awake while a piece of work runs: Windows will not sleep, and the screen will not turn off or lock from idle (unless keep_screen_on is false or the user turned 'Keep screen on' off). Use it before work that may run longer than ~20 minutes (long builds, test suites, background jobs, waiting on CI) and call keep_awake_off with the same key when that work is done. Each call sets a hold named by key: the same key replaces its hold, different keys (e.g. parallel subagents) are independent, and the PC stays awake until every hold is released. Without minutes a hold lasts until released; with minutes (1-300) it ends by itself. All holds are released automatically if this session ends or crashes. Starts the KeepAwake tray app if needed.",
 "inputSchema":{"type":"object","properties":{
   "key":{"type":"string","maxLength":40,"description":"Name of this piece of work. Omit for the main task; parallel subagents should each pass their own (e.g. 'tests', 'build')."},
   "reason":{"type":"string","maxLength":200,"description":"Short description of the work, shown in the tray menu (e.g. 'running the full test suite')."},
   "minutes":{"type":"integer","minimum":1,"maximum":300,"description":"Optional upper bound: release this hold after this many minutes. Omit to hold until keep_awake_off."},
   "keep_screen_on":{"type":"boolean","description":"Whether this hold also keeps the display on. Omit to follow the user's 'Keep screen on' setting. Affects only this hold."}},
  "additionalProperties":false},
 "annotations":{"readOnlyHint":false,"destructiveHint":false,"idempotentHint":true,"openWorldHint":false}},
{"name":"keep_awake_off",
 "title":"Release keep-awake",
 "description":"Release a keep-awake hold when its long-running work is finished: the hold named by key (omit for the main task), or every hold of this session with all=true. When no holds, leases or manual switch remain, Windows goes back to its normal sleep and screen-off behaviour; nothing is forced (the PC does not sleep right away). Never affects the user's manual switch or other sessions.",
 "inputSchema":{"type":"object","properties":{
   "key":{"type":"string","maxLength":40,"description":"The key used with keep_awake_on. Omit for the main task."},
   "all":{"type":"boolean","description":"Release every hold of this session (e.g. at the end of the whole task)."}},
  "additionalProperties":false},
 "annotations":{"readOnlyHint":false,"destructiveHint":false,"idempotentHint":true,"openWorldHint":false}},
{"name":"keep_awake_status",
 "title":"Keep-awake status",
 "description":"Report whether the PC is kept awake and why: this session's lease (thisSession), other leases, the user's manual switch, time left, and whether the screen is kept on.",
 "inputSchema":{"type":"object","properties":{},"additionalProperties":false},
 "annotations":{"readOnlyHint":true,"openWorldHint":false}}
])JSON";

Session g_session;
DWORD g_owner = 0;

void Send(const std::string& json) {
    fwrite(json.data(), 1, json.size(), stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

void SendResult(const JVal& id, const std::string& result) {
    Send("{\"jsonrpc\":\"2.0\",\"id\":" + JDump(id) + ",\"result\":" + result + "}");
}

void SendError(const JVal& id, int code, const std::string& msg) {
    Send("{\"jsonrpc\":\"2.0\",\"id\":" + JDump(id) + ",\"error\":{\"code\":" + std::to_string(code) +
         ",\"message\":" + JQuote(msg) + "}}");
}

std::string ToolResult(const std::string& appJson, const std::string& lead = "") {
    JVal v;
    bool isError = true;
    std::string text = appJson;
    if (JParser(appJson).parse(v)) {
        const JVal* ok = v.get("ok");
        isError = !(ok && ok->type == JVal::Bool && ok->b);
        const JVal* summary = v.get("summary");
        const JVal* error = v.get("error");
        if (error && error->type == JVal::Str) text = "Error: " + error->s;
        else if (summary && summary->type == JVal::Str) text = lead + summary->s + "\n" + appJson;
    }
    return "{\"content\":[{\"type\":\"text\",\"text\":" + JQuote(text) + "}],\"isError\":" +
           (isError ? "true" : "false") + "}";
}

std::string SessionCall(const std::string& cmd, bool launch, const std::string& lead = "") {
    std::string reply, err;
    if (g_session.send(cmd, launch, reply, err)) return ToolResult(reply, lead);
    if (!err.empty()) return ToolResult(ErrorJson(err));
    return ToolResult(kNotRunning, lead);
}

// Keys travel as one token: keep [A-Za-z0-9_.-], map the rest to '-'.
std::string KeyArg(const JVal* args, std::string& error) {
    const JVal* k = args && args->type == JVal::Obj ? args->get("key") : nullptr;
    if (!k || k->type == JVal::Null) return "";
    if (k->type != JVal::Str) { error = "key must be a string"; return ""; }
    std::string key = k->s.substr(0, 40);
    for (char& c : key)
        if (!isalnum((unsigned char)c) && c != '_' && c != '.' && c != '-') c = '-';
    if (key.empty()) { error = "key must not be empty"; return ""; }
    return " key=" + key;
}

std::string CallTool(const std::string& name, const JVal* args) {
    if (name == "keep_awake_status") return SessionCall("status", false);
    if (name == "keep_awake_off") {
        std::string err;
        std::string cmd = "release" + KeyArg(args, err);
        if (!err.empty()) return ToolResult(ErrorJson(err));
        if (args && args->type == JVal::Obj)
            if (const JVal* a = args->get("all"); a && a->type == JVal::Bool && a->b) cmd = "release all";
        return SessionCall(cmd, false, "Released. ");
    }
    if (name == "keep_awake_on") {
        if (!g_owner) return ToolResult(ErrorJson("could not determine the session process"));
        std::string err;
        std::string cmd = "lease " + std::to_string(g_owner) + KeyArg(args, err);
        if (!err.empty()) return ToolResult(ErrorJson(err));
        std::string reason;
        if (args && args->type == JVal::Obj) {
            if (const JVal* m = args->get("minutes"); m && m->type != JVal::Null) {
                if (m->type != JVal::Num || m->n != (double)(long long)m->n || m->n < 1 || m->n > kMaxMinutes)
                    return ToolResult(ErrorJson("minutes must be a whole number from 1 to 300"));
                cmd += " " + std::to_string((long long)m->n);
            }
            if (const JVal* s = args->get("keep_screen_on"); s && s->type == JVal::Bool)
                cmd += s->b ? " screen=on" : " screen=off";
            if (const JVal* r = args->get("reason"); r && r->type == JVal::Str) reason = r->s;
        }
        for (char& c : reason)
            if (c == '\r' || c == '\n') c = ' ';
        TruncateUtf8(reason, kMaxReason);  // the app reads at most this much anyway
        if (!reason.empty()) cmd += " -- " + reason;
        return SessionCall(cmd, true, "Hold set; call keep_awake_off with the same key when the work is done. ");
    }
    return "";
}

int RunMcp() {
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    g_owner = OwnerPid();
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        JVal msg;
        JVal nullId;
        if (!JParser(line).parse(msg) || msg.type != JVal::Obj) {
            SendError(nullId, -32700, "parse error");
            continue;
        }
        const JVal* id = msg.get("id");
        const JVal* method = msg.get("method");
        if (!method || method->type != JVal::Str) continue;  // a response or junk: ignore
        if (!id) continue;                                    // notification
        const std::string& m = method->s;
        const JVal* params = msg.get("params");

        if (m == "initialize") {
            std::string version = "2025-06-18";
            if (params) {
                const JVal* pv = params->get("protocolVersion");
                if (pv && pv->type == JVal::Str) version = pv->s;
            }
            SendResult(*id, "{\"protocolVersion\":" + JQuote(version) +
                                ",\"capabilities\":{\"tools\":{}},"
                                "\"serverInfo\":{\"name\":\"keepawake\",\"title\":\"KeepAwake\",\"version\":\"" KEEPAWAKE_VERSION_STR "\"},"
                                "\"instructions\":\"Keeps this Windows PC awake while the session runs long work. "
                                "Windows turns the screen off after about 30 minutes idle and may sleep, which can stall long jobs. "
                                "Call keep_awake_on before work that may exceed ~20 minutes, and keep_awake_off as soon as it is done. "
                                "The lease is released automatically if the session ends or crashes.\"}");
        } else if (m == "ping") {
            SendResult(*id, "{}");
        } else if (m == "tools/list") {
            // MCP stdio frames are single lines: drop the literal's line breaks (none are inside strings).
            std::string tools = kTools;
            for (char& c : tools)
                if (c == '\n' || c == '\r') c = ' ';
            SendResult(*id, "{\"tools\":" + tools + "}");
        } else if (m == "tools/call") {
            const JVal* name = params ? params->get("name") : nullptr;
            const JVal* args = params ? params->get("arguments") : nullptr;
            std::string result = name && name->type == JVal::Str ? CallTool(name->s, args) : "";
            if (result.empty()) SendError(*id, -32602, "unknown tool");
            else SendResult(*id, result);
        } else {
            SendError(*id, -32601, "method not found: " + m);
        }
    }
    return 0;  // stdin closed: the session ended; closing the pipe releases the lease
}

// ---------- Claude Code Stop hook ----------

// Blocks the first stop of a turn while this session still holds a lease, so Claude either
// releases it or confirms that background work still needs it. Never blocks twice in a row
// (stop_hook_active), never fails the turn.
int RunStopHook() {
    std::string input((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
    JVal in;
    if (JParser(input).parse(in)) {
        const JVal* active = in.get("stop_hook_active");
        if (active && active->type == JVal::Bool && active->b) return 0;
    }
    std::string reply, err;
    if (!Call("status", reply, err)) return 0;  // app not running (or not ours): nothing held
    JVal st;
    if (!JParser(reply).parse(st)) return 0;
    const JVal* leases = st.get("leases");
    if (!leases || leases->type != JVal::Arr || leases->items.empty()) return 0;

    // Same owner rule as the MCP server (nearest claude.exe ancestor), so a session started
    // inside another session's shell only sees its own lease.
    DWORD me = OwnerPid();
    for (const JVal& l : leases->items) {
        const JVal* owner = l.get("ownerPid");
        if (!owner || owner->type != JVal::Num || (DWORD)owner->n != me) continue;
        std::string keys;
        if (const JVal* holds = l.get("holds"); holds && holds->type == JVal::Arr)
            for (const JVal& h : holds->items)
                if (const JVal* k = h.get("key"); k && k->type == JVal::Str) keys += (keys.empty() ? "" : ", ") + k->s;
        std::string reason =
            "KeepAwake: this session still holds keep-awake (holds: " + keys + "), so the PC is prevented from sleeping. "
            "If that long-running work is finished, call the keepawake MCP tool keep_awake_off (all=true releases every hold). "
            "If background work you started is still running and will notify you, keep it and simply end your turn.";
        Send("{\"decision\":\"block\",\"reason\":" + JQuote(reason) + "}");
        return 0;
    }
    return 0;
}

int Usage() {
    fprintf(stderr,
            "usage: keepawake-cli status | on [minutes] [--screen on|off] | off | quit | mcp | hook-stop\n"
            "  minutes: 1..300 (omit to stay awake until turned off)\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return Usage();
    std::string verb = argv[1];
    if (verb == "mcp") return RunMcp();
    if (verb == "hook-stop") return RunStopHook();

    std::string reply;
    if (verb == "status") reply = Run("status", false);
    else if (verb == "off") reply = Run("off", false);
    else if (verb == "quit") reply = Run("quit", false);
    else if (verb == "on") {
        std::string cmd = "on";
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--screen" && i + 1 < argc) {
                std::string v = argv[++i];
                if (v != "on" && v != "off") return Usage();
                cmd += " screen=" + v;
            } else {
                cmd += " " + a;
            }
        }
        reply = Run(cmd, true);
    } else {
        return Usage();
    }
    printf("%s\n", reply.c_str());
    JVal v;
    if (JParser(reply).parse(v)) {
        const JVal* ok = v.get("ok");
        if (ok && ok->type == JVal::Bool && !ok->b) return 1;
    }
    return 0;
}
