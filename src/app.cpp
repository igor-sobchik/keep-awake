// KeepAwake.exe - tray app that keeps Windows awake on demand.
//
// The PC is kept awake while EITHER
//   * the manual switch is on (tray menu or `keepawake-cli on`), until turned off or for a period, OR
//   * at least one session lease is held (an LLM session through the MCP server).
// Otherwise the app holds no power request and Windows behaves normally (nothing is forced).
//
// Leases are RAII-like: a lease belongs to one pipe connection and to an owner process
// (the Claude/LLM process) and holds named pieces of work (holds). A hold ends when released or
// when its period ends; the whole lease is dropped when its last hold ends, when the connection
// closes (MCP server exited or crashed) or when the owner process exits.
// The display is kept on if the manual switch wants it (user setting) or any hold does.
//
// Pipe protocol (\\.\pipe\KeepAwake-<user>, message mode, one JSON reply per message):
//   status
//   on [minutes] [screen=on|off]        manual switch on; never shortens a period already set
//   off                                 manual switch off (leases stay)
//   screen on|off                       the user's "Keep screen on" setting
//   lease <ownerPid> [key=K] [minutes] [screen=on|off] [-- reason]
//                                       set hold K (default "default") in THIS connection's lease;
//                                       screen=... applies to that hold only
//   release [key=K | all]               drop one hold / all holds; the lease ends with its last hold
//   quit
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <objidl.h>
#include <algorithm>
using std::max;
using std::min;
#include <gdiplus.h>
#include <atomic>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include "common.h"
#include "icons.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "gdiplus.lib")

namespace {

constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT WM_PIPECMD = WM_APP + 2;
constexpr UINT WM_CONNCLOSED = WM_APP + 3;  // wParam = connection id
constexpr UINT WM_OWNEREXIT = WM_APP + 4;   // wParam = lease serial
constexpr UINT_PTR TIMER_TICK = 1;

enum MenuId : UINT {
    ID_TOGGLE = 100,
    ID_SCREEN,
    ID_STARTUP,
    ID_RELEASE_ALL,
    ID_EXIT,
    ID_TIMED_BASE = 200,
};

const int kIntervals[] = {15, 30, 60, 90, 120, 180, 240, 300};

enum class Mode { Off, Indefinite, Timed };

struct Period {
    int minutes = 0;          // 0 = until released / turned off
    ULONGLONG endTick = 0;    // GetTickCount64 at the end (counts sleep time too)
    SYSTEMTIME endLocal{};    // the same moment as local wall time

    void start(int mins) {
        minutes = mins;
        if (mins <= 0) return;
        endTick = GetTickCount64() + (ULONGLONG)mins * 60000ULL;
        SYSTEMTIME now;
        GetLocalTime(&now);
        FILETIME ft;
        SystemTimeToFileTime(&now, &ft);
        ULARGE_INTEGER u{};
        u.LowPart = ft.dwLowDateTime;
        u.HighPart = ft.dwHighDateTime;
        u.QuadPart += (ULONGLONG)mins * 60ULL * 10000000ULL;
        ft.dwLowDateTime = u.LowPart;
        ft.dwHighDateTime = u.HighPart;
        FileTimeToSystemTime(&ft, &endLocal);
    }
    bool timed() const { return minutes > 0; }
    long long secondsLeft() const {
        if (!timed()) return 0;
        ULONGLONG now = GetTickCount64();
        return now >= endTick ? 0 : (long long)((endTick - now + 999) / 1000);
    }
    bool expired() const { return timed() && secondsLeft() <= 0; }
};

// One piece of work inside a session (the main task, or one subagent), named by key.
struct Hold {
    Period period;
    std::string reason;
    int screen = -1;  // -1 follow the user's "Keep screen on" setting, 0 no, 1 yes
};

// A session's lease: alive while it has holds. Owned by one pipe connection + owner process.
struct Lease {
    int serial = 0;
    DWORD ownerPid = 0;
    HANDLE ownerProcess = nullptr;
    HANDLE wait = nullptr;
    std::map<std::string, Hold> holds;
};

struct State {
    Mode mode = Mode::Off;
    Period manual;
    bool keepScreen = true;
    std::map<int, Lease> leases;  // by connection id
    int nextSerial = 1;
} g;

HWND g_hwnd = nullptr;
HICON g_iconOn = nullptr, g_iconOff = nullptr;
UINT g_taskbarCreated = 0;
NOTIFYICONDATAW g_nid{};
std::wstring g_lastTip;
bool g_lastActive = false;

const wchar_t* kRegKey = L"Software\\KeepAwake";
const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* kRunValue = L"KeepAwake";

// ---------- settings ----------

bool ReadDword(const wchar_t* key, const wchar_t* name, DWORD* out) {
    DWORD v = 0, sz = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr, &v, &sz) != ERROR_SUCCESS) return false;
    *out = v;
    return true;
}

void SaveKeepScreen() {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        DWORD v = g.keepScreen ? 1 : 0;
        RegSetValueExW(k, L"KeepScreenOn", 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
        RegCloseKey(k);
    }
}

std::wstring ExePath() {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)std::size(buf));
    return std::wstring(buf, n);
}

bool StartupEnabled() {
    wchar_t buf[MAX_PATH * 2];
    DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, buf, &sz) != ERROR_SUCCESS) return false;
    return std::wstring(buf).find(ExePath()) != std::wstring::npos;
}

void SetStartup(bool enable) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    if (enable) {
        std::wstring cmd = L"\"" + ExePath() + L"\"";
        RegSetValueExW(k, kRunValue, 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, kRunValue);
    }
    RegCloseKey(k);
}

// ---------- icons ----------

bool LightTaskbar() {
    DWORD v = 0;
    return ReadDword(L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"SystemUsesLightTheme", &v) && v != 0;
}

void BuildIcons() {
    if (g_iconOn) DestroyIcon(g_iconOn);
    if (g_iconOff) DestroyIcon(g_iconOff);
    int size = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem());
    uint32_t fg = LightTaskbar() ? 0xFF1A1A1A : 0xFFFFFFFF;
    g_iconOn = CreateCupIcon(size, true, fg);
    g_iconOff = CreateCupIcon(size, false, fg);
}

// ---------- text ----------

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring FormatDuration(int minutes) {
    int h = minutes / 60, m = minutes % 60;
    std::wstring s;
    if (h > 0) s = std::to_wstring(h) + (h == 1 ? L" hour" : L" hours");
    if (m > 0) {
        if (!s.empty()) s += L" ";
        s += std::to_wstring(m) + L" minutes";
    }
    return s;
}

std::wstring FormatLeft(long long secs) {
    long long mins = (secs + 59) / 60;
    if (mins <= 1) return L"less than a minute";
    long long h = mins / 60, m = mins % 60;
    if (h == 0) return std::to_wstring(m) + L" min";
    return std::to_wstring(h) + L" h " + std::to_wstring(m) + L" min";
}

std::wstring FormatClock(const SYSTEMTIME& st) {
    wchar_t buf[64];
    if (GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr, buf, 64) > 0) return buf;
    wchar_t fb[16];
    swprintf_s(fb, L"%02d:%02d", st.wHour, st.wMinute);
    return fb;
}

std::wstring PeriodText(const Period& p) {
    if (!p.timed()) return L"";
    return FormatLeft(p.secondsLeft()) + L" left (until " + FormatClock(p.endLocal) + L")";
}

bool IsActive() { return g.mode != Mode::Off || !g.leases.empty(); }

std::wstring ManualLine() {
    switch (g.mode) {
        case Mode::Off: return L"";
        case Mode::Indefinite: return L"Awake until turned off";
        case Mode::Timed: return L"Awake — " + PeriodText(g.manual);
    }
    return L"";
}

// Cuts a UTF-16 string to at most maxChars without splitting a surrogate pair.
void TruncateW(std::wstring& s, size_t maxChars) {
    if (s.size() <= maxChars) return;
    size_t n = maxChars;
    if (n > 0 && IS_HIGH_SURROGATE(s[n - 1])) --n;
    s.resize(n);
}

std::wstring HoldLine(const std::string& key, const Hold& h) {
    std::wstring s = L"Claude: " + Widen(h.reason.empty() ? key : h.reason);
    if (s.size() > 70) {
        TruncateW(s, 67);
        s += L"...";
    }
    s += h.period.timed() ? L" — " + PeriodText(h.period) : L" — until its task is done";
    return s;
}

bool HoldWantsScreen(const Hold& h) { return h.screen < 0 ? g.keepScreen : h.screen == 1; }

// The display is kept on if the manual switch wants it or any hold does.
bool WantsDisplay() {
    if (g.mode != Mode::Off && g.keepScreen) return true;
    for (auto& [id, l] : g.leases)
        for (auto& [k, h] : l.holds)
            if (HoldWantsScreen(h)) return true;
    return false;
}

std::wstring SummaryLine() {
    if (!IsActive()) return L"Off — normal Windows sleep";
    std::wstring s = ManualLine();
    if (!g.leases.empty()) {
        std::wstring ls = g.leases.size() == 1 ? L"held by 1 Claude session"
                                               : L"held by " + std::to_wstring(g.leases.size()) + L" Claude sessions";
        s = s.empty() ? L"Awake — " + ls : s + L"; " + ls;
    }
    return s;
}

// ---------- state ----------

void ApplyExecutionState() {
    EXECUTION_STATE f = ES_CONTINUOUS;
    if (IsActive()) {
        f |= ES_SYSTEM_REQUIRED;
        if (WantsDisplay()) f |= ES_DISPLAY_REQUIRED;
    }
    // ES_CONTINUOUS alone clears this thread's request: Windows decides again, nothing is forced.
    SetThreadExecutionState(f);
}

void UpdateTray(bool force = false) {
    std::wstring tip = L"KeepAwake: " + SummaryLine();
    TruncateW(tip, 127);
    bool active = IsActive();
    if (!force && tip == g_lastTip && active == g_lastActive) return;
    g_lastTip = tip;
    g_lastActive = active;
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    g_nid.hIcon = active ? g_iconOn : g_iconOff;
    wcscpy_s(g_nid.szTip, tip.c_str());
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

void AddTrayIcon() {
    g_nid = {};
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = IsActive() ? g_iconOn : g_iconOff;
    std::wstring tip = L"KeepAwake: " + SummaryLine();
    TruncateW(tip, 127);
    wcscpy_s(g_nid.szTip, tip.c_str());
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    g_nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
    g_lastTip = tip;
    g_lastActive = IsActive();
}

// Call after any change of mode or leases.
void Refresh() {
    if (IsActive()) SetTimer(g_hwnd, TIMER_TICK, 1000, nullptr);
    else KillTimer(g_hwnd, TIMER_TICK);
    ApplyExecutionState();
    UpdateTray(true);
}

void SetMode(Mode mode, int minutes = 0) {
    g.mode = mode;
    g.manual = Period{};
    if (mode == Mode::Timed) g.manual.start(minutes);
    Refresh();
}

void CloseLeaseHandles(Lease& l) {
    if (l.wait) UnregisterWaitEx(l.wait, INVALID_HANDLE_VALUE);  // waits for a running callback
    if (l.ownerProcess) CloseHandle(l.ownerProcess);
    l.wait = nullptr;
    l.ownerProcess = nullptr;
}

void DropLease(int connId) {
    auto it = g.leases.find(connId);
    if (it == g.leases.end()) return;
    CloseLeaseHandles(it->second);
    g.leases.erase(it);
    Refresh();
}

void DropAllLeases() {
    for (auto& [id, l] : g.leases) CloseLeaseHandles(l);
    g.leases.clear();
    Refresh();
}

VOID CALLBACK OnOwnerExit(PVOID ctx, BOOLEAN) {
    PostMessageW(g_hwnd, WM_OWNEREXIT, (WPARAM)(INT_PTR)ctx, 0);
}

// Sets (or replaces) the hold `key` in this connection's lease. Returns an error or "".
std::string TakeHold(int connId, DWORD ownerPid, const std::string& key, int minutes, int screen,
                     const std::string& reason) {
    auto it = g.leases.find(connId);
    if (it != g.leases.end() && it->second.ownerPid != ownerPid) {  // owner changed: start over
        CloseLeaseHandles(it->second);
        g.leases.erase(it);
        it = g.leases.end();
    }
    if (it == g.leases.end()) {
        HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, ownerPid);
        if (!proc) return "owner process " + std::to_string(ownerPid) + " not found";
        if (WaitForSingleObject(proc, 0) == WAIT_OBJECT_0) {  // exited, object kept alive by another handle
            CloseHandle(proc);
            return "owner process " + std::to_string(ownerPid) + " has exited";
        }
        Lease l;
        l.serial = g.nextSerial++;
        l.ownerPid = ownerPid;
        l.ownerProcess = proc;
        it = g.leases.emplace(connId, std::move(l)).first;
        RegisterWaitForSingleObject(&it->second.wait, proc, OnOwnerExit, (PVOID)(INT_PTR)it->second.serial,
                                    INFINITE, WT_EXECUTEONLYONCE | WT_EXECUTEINWAITTHREAD);
    }
    Hold h;
    h.reason = reason;
    h.screen = screen;
    h.period.start(minutes);
    it->second.holds[key] = h;
    Refresh();
    return "";
}

// Releases one hold (or all with key "*"); the lease ends with its last hold.
void ReleaseHold(int connId, const std::string& key) {
    auto it = g.leases.find(connId);
    if (it == g.leases.end()) return;
    if (key == "*") it->second.holds.clear();
    else it->second.holds.erase(key);
    if (it->second.holds.empty()) DropLease(connId);
    else Refresh();
}

// ---------- JSON ----------

std::string JsonEscape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if ((unsigned char)c < 0x20) { char b[8]; sprintf_s(b, "\\u%04x", c); o += b; }
        else o += c;
    }
    return o;
}

std::string IsoLocal(const SYSTEMTIME& t) {
    char iso[32];
    sprintf_s(iso, "%04d-%02d-%02dT%02d:%02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return iso;
}

std::string PeriodJson(const Period& p) {
    if (!p.timed()) return ",\"until\":\"released\"";
    return ",\"durationMinutes\":" + std::to_string(p.minutes) + ",\"secondsRemaining\":" +
           std::to_string(p.secondsLeft()) + ",\"endsAtLocal\":\"" + IsoLocal(p.endLocal) + "\"";
}

std::string HoldsJson(const Lease& l) {
    std::string o = "[";
    bool first = true;
    for (auto& [k, h] : l.holds) {
        if (!first) o += ",";
        first = false;
        o += "{\"key\":\"" + JsonEscape(k) + "\",\"reason\":\"" + JsonEscape(h.reason) + "\",\"screen\":\"" +
             (h.screen < 0 ? "default" : h.screen ? "on" : "off") + "\"" + PeriodJson(h.period) + "}";
    }
    return o + "]";
}

std::string LeaseJson(const Lease& l) {
    return "{\"ownerPid\":" + std::to_string(l.ownerPid) + ",\"holds\":" + HoldsJson(l) + "}";
}

// connId < 0: no "thisSession" field. `note` explains a request that changed nothing.
std::string StatusJson(int connId, const std::string& note = "") {
    std::ostringstream o;
    const char* mode = g.mode == Mode::Off ? "off" : g.mode == Mode::Indefinite ? "indefinite" : "timed";
    o << "{\"ok\":true,\"running\":true"
      << ",\"active\":" << (IsActive() ? "true" : "false")
      << ",\"screenKeptOn\":" << (IsActive() && WantsDisplay() ? "true" : "false")
      << ",\"keepScreenOn\":" << (g.keepScreen ? "true" : "false")
      << ",\"manual\":{\"mode\":\"" << mode << "\"";
    if (g.mode == Mode::Timed) o << PeriodJson(g.manual);
    o << "},\"leases\":[";
    bool first = true;
    for (auto& [id, l] : g.leases) {
        if (!first) o << ",";
        first = false;
        o << LeaseJson(l);
    }
    o << "]";
    if (connId >= 0) {
        auto it = g.leases.find(connId);
        if (it == g.leases.end()) o << ",\"thisSession\":{\"held\":false,\"holds\":[]}";
        else o << ",\"thisSession\":{\"held\":true,\"holds\":" << HoldsJson(it->second) << "}";
    }
    if (!note.empty()) o << ",\"note\":\"" << JsonEscape(note) << "\"";
    o << ",\"summary\":\"" << JsonEscape(ToUtf8(SummaryLine())) << "\"}";
    return o.str();
}

std::string ErrorJson(const std::string& msg) { return "{\"ok\":false,\"error\":\"" + JsonEscape(msg) + "\"}"; }

bool ParseMinutes(const std::string& s, int* out) {
    char* end = nullptr;
    long v = strtol(s.c_str(), &end, 10);
    if (!end || *end || v < 0 || v > kMaxMinutes) return false;
    *out = (int)v;
    return true;
}

// Runs on the UI thread (the pipe threads SendMessage here): the execution state
// belongs to the thread that set it, and all state lives on this thread.
std::string HandleCommand(int connId, const std::string& line) {
    std::string head = line, reason;
    if (size_t p = line.find(" -- "); p != std::string::npos) {
        head = line.substr(0, p);
        reason = line.substr(p + 4);
        TruncateUtf8(reason, kMaxReason);
    }
    std::istringstream in(head);
    std::vector<std::string> t;
    for (std::string w; in >> w;) t.push_back(w);
    if (t.empty() || t[0] == "status") return StatusJson(connId);

    const std::string minutesError = "minutes must be a whole number from 1 to " + std::to_string(kMaxMinutes);
    auto screenFlag = [](const std::string& s) {
        if (s == "screen=on") { g.keepScreen = true; SaveKeepScreen(); return true; }
        if (s == "screen=off") { g.keepScreen = false; SaveKeepScreen(); return true; }
        return false;
    };

    if (t[0] == "off") {
        SetMode(Mode::Off);
        return StatusJson(connId);
    }
    if (t[0] == "on") {
        int minutes = 0;
        for (size_t i = 1; i < t.size(); ++i) {
            if (screenFlag(t[i])) continue;
            if (!ParseMinutes(t[i], &minutes) || minutes == 0) return ErrorJson(minutesError);
        }
        // Over the pipe "on" never shortens what is already set (another caller or the user may
        // rely on it). The tray menu still sets exactly what is clicked.
        if (minutes > 0 && g.mode == Mode::Indefinite)
            return StatusJson(connId, "already on until turned off; kept that");
        if (minutes > 0 && g.mode == Mode::Timed && g.manual.secondsLeft() >= (long long)minutes * 60)
            return StatusJson(connId, "a longer period was already set; kept it");
        SetMode(minutes > 0 ? Mode::Timed : Mode::Indefinite, minutes);
        return StatusJson(connId);
    }
    if (t[0] == "lease") {
        if (t.size() < 2) return ErrorJson("lease needs the owner process id");
        char* end = nullptr;
        unsigned long pid = strtoul(t[1].c_str(), &end, 10);
        if (!end || *end || pid == 0) return ErrorJson("bad owner process id");
        int minutes = 0, screen = -1;
        std::string key = "default";
        for (size_t i = 2; i < t.size(); ++i) {
            if (t[i] == "screen=on") screen = 1;
            else if (t[i] == "screen=off") screen = 0;
            else if (t[i].rfind("key=", 0) == 0 && t[i].size() > 4) { key = t[i].substr(4); TruncateUtf8(key, 60); }
            else if (!ParseMinutes(t[i], &minutes)) return ErrorJson(minutesError);
        }
        std::string err = TakeHold(connId, (DWORD)pid, key, minutes, screen, reason);
        if (!err.empty()) return ErrorJson(err);
        return StatusJson(connId);
    }
    if (t[0] == "release") {
        std::string key = "default";
        for (size_t i = 1; i < t.size(); ++i) {
            if (t[i] == "all") key = "*";
            else if (t[i].rfind("key=", 0) == 0 && t[i].size() > 4) { key = t[i].substr(4); TruncateUtf8(key, 60); }
        }
        ReleaseHold(connId, key);
        return StatusJson(connId);
    }
    if (t[0] == "screen" && t.size() == 2 && (t[1] == "on" || t[1] == "off")) {
        g.keepScreen = t[1] == "on";
        SaveKeepScreen();
        ApplyExecutionState();
        return StatusJson(connId);
    }
    if (t[0] == "quit") {
        PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
        return "{\"ok\":true,\"running\":false,\"active\":false}";
    }
    return ErrorJson("unknown command: " + t[0]);
}

// ---------- pipe server ----------

struct PipeRequest {
    int connId;
    std::string request;
    std::string response;
};

std::atomic<int> g_nextConn{1};

// Only this Windows user may open the pipe (the default DACL also lets other users read it).
// nullptr (default security) if the descriptor can't be built.
SECURITY_ATTRIBUTES* PipeSecurity() {
    static SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
    static bool built = false;
    if (!built) {
        built = true;
        std::wstring sid = ProcessUserSid(GetCurrentProcess());
        std::wstring sddl = L"D:P(A;;GA;;;" + sid + L")";
        if (sid.empty() || !ConvertStringSecurityDescriptorToSecurityDescriptorW(
                               sddl.c_str(), SDDL_REVISION_1, &sa.lpSecurityDescriptor, nullptr))
            sa.lpSecurityDescriptor = nullptr;
    }
    return sa.lpSecurityDescriptor ? &sa : nullptr;
}

HANDLE CreatePipeInstance(const std::wstring& name, bool first) {
    DWORD openMode = PIPE_ACCESS_DUPLEX | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
    return CreateNamedPipeW(name.c_str(), openMode,
                            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                            PIPE_UNLIMITED_INSTANCES, 4096, 4096, 0, PipeSecurity());
}

// One thread per connection. A connection may send many messages; its lease ends with it.
void ServeConnection(HANDLE h, int connId) {
    char buf[2048];
    std::string msg;
    for (;;) {
        DWORD rd = 0;
        BOOL ok = ReadFile(h, buf, sizeof(buf), &rd, nullptr);
        if (!ok && GetLastError() == ERROR_MORE_DATA) {  // a message longer than buf: read the rest
            msg.append(buf, rd);
            if (msg.size() > 65536) break;  // not a KeepAwake client
            continue;
        }
        if (!ok) break;  // closed or broken
        msg.append(buf, rd);
        if (msg.empty()) continue;
        PipeRequest req{connId, std::move(msg), {}};
        msg.clear();
        if (!SendMessageW(g_hwnd, WM_PIPECMD, 0, reinterpret_cast<LPARAM>(&req)) && req.response.empty())
            req.response = ErrorJson("app is shutting down");
        DWORD wr = 0;
        if (!WriteFile(h, req.response.data(), (DWORD)req.response.size(), &wr, nullptr)) break;
    }
    PostMessageW(g_hwnd, WM_CONNCLOSED, (WPARAM)connId, 0);
    DisconnectNamedPipe(h);
    CloseHandle(h);
}

void PipeThread() {
    const std::wstring name = PipeName();
    HANDLE next = CreatePipeInstance(name, true);
    if (next == INVALID_HANDLE_VALUE) return;  // someone else owns the name
    for (;;) {
        HANDLE h = next;
        BOOL connected = ConnectNamedPipe(h, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
        next = CreatePipeInstance(name, false);  // keep one listening
        if (connected) std::thread(ServeConnection, h, g_nextConn++).detach();
        else CloseHandle(h);
        while (next == INVALID_HANDLE_VALUE) {
            Sleep(500);
            next = CreatePipeInstance(name, false);
        }
    }
}

// ---------- menu ----------

void ShowMenu(int x, int y) {
    HMENU m = CreatePopupMenu();
    if (!IsActive()) AppendMenuW(m, MF_STRING | MF_GRAYED, 0, SummaryLine().c_str());
    if (g.mode != Mode::Off) AppendMenuW(m, MF_STRING | MF_GRAYED, 0, ManualLine().c_str());
    for (auto& [id, l] : g.leases)
        for (auto& [k, h] : l.holds) AppendMenuW(m, MF_STRING | MF_GRAYED, 0, HoldLine(k, h).c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g.mode != Mode::Off ? MF_CHECKED : 0), ID_TOGGLE, L"Keep awake forever");

    HMENU sub = CreatePopupMenu();
    for (int i = 0; i < (int)std::size(kIntervals); ++i) {
        bool current = g.mode == Mode::Timed && g.manual.minutes == kIntervals[i];
        AppendMenuW(sub, MF_STRING | (current ? MF_CHECKED : 0), ID_TIMED_BASE + i, FormatDuration(kIntervals[i]).c_str());
    }
    AppendMenuW(m, MF_POPUP | (g.mode == Mode::Timed ? MF_CHECKED : 0), (UINT_PTR)sub, L"Keep awake for");
    if (!g.leases.empty()) AppendMenuW(m, MF_STRING, ID_RELEASE_ALL, L"Release Claude sessions");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g.keepScreen ? MF_CHECKED : 0), ID_SCREEN, L"Keep screen on");
    AppendMenuW(m, MF_STRING | (StartupEnabled() ? MF_CHECKED : 0), ID_STARTUP, L"Start with Windows");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Exit");

    SetForegroundWindow(g_hwnd);
    UINT align = GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
    UINT cmd = (UINT)TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | align,
                                      x, y, g_hwnd, nullptr);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);  // destroys the submenu too

    if (cmd == ID_TOGGLE) {
        SetMode(g.mode == Mode::Off ? Mode::Indefinite : Mode::Off);
    } else if (cmd == ID_RELEASE_ALL) {
        DropAllLeases();
    } else if (cmd == ID_SCREEN) {
        g.keepScreen = !g.keepScreen;
        SaveKeepScreen();
        ApplyExecutionState();
    } else if (cmd == ID_STARTUP) {
        SetStartup(!StartupEnabled());
    } else if (cmd == ID_EXIT) {
        DestroyWindow(g_hwnd);
    } else if (cmd >= ID_TIMED_BASE && cmd < ID_TIMED_BASE + std::size(kIntervals)) {
        SetMode(Mode::Timed, kIntervals[cmd - ID_TIMED_BASE]);
    }
}

void OnTick() {
    bool changed = false;
    if (g.mode == Mode::Timed && g.manual.expired()) {
        g.mode = Mode::Off;
        g.manual = Period{};
        changed = true;
    }
    for (auto it = g.leases.begin(); it != g.leases.end();) {
        auto& holds = it->second.holds;
        for (auto h = holds.begin(); h != holds.end();) {
            if (h->second.period.expired()) {
                h = holds.erase(h);
                changed = true;
            } else {
                ++h;
            }
        }
        if (holds.empty()) {
            CloseLeaseHandles(it->second);
            it = g.leases.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    if (changed) Refresh();
    else UpdateTray();
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_taskbarCreated && g_taskbarCreated != 0) {  // Explorer restarted
        AddTrayIcon();
        return 0;
    }
    switch (msg) {
        case WM_TRAY:
            switch (LOWORD(lp)) {
                case WM_CONTEXTMENU:
                    ShowMenu(GET_X_LPARAM(wp), GET_Y_LPARAM(wp));
                    break;
                // A left click on the icon does nothing on purpose: an accidental click must not
                // keep the PC awake. "Keep awake forever" is only set from the context menu.
            }
            return 0;
        case WM_PIPECMD: {
            auto* req = reinterpret_cast<PipeRequest*>(lp);
            req->response = HandleCommand(req->connId, req->request);
            return 1;
        }
        case WM_CONNCLOSED:
            DropLease((int)wp);
            return 0;
        case WM_OWNEREXIT:
            for (auto& [id, l] : g.leases) {
                if (l.serial == (int)wp) {
                    DropLease(id);
                    break;
                }
            }
            return 0;
        case WM_TIMER:
            if (wp == TIMER_TICK) OnTick();
            return 0;
        case WM_SETTINGCHANGE:
            if (lp && wcscmp(reinterpret_cast<const wchar_t*>(lp), L"ImmersiveColorSet") == 0) {
                BuildIcons();
                UpdateTray(true);
            }
            return 0;
        case WM_DISPLAYCHANGE:
        case WM_DPICHANGED:
            BuildIcons();
            UpdateTray(true);
            return 0;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, TIMER_TICK);
            g.mode = Mode::Off;
            for (auto& [id, l] : g.leases) CloseLeaseHandles(l);
            g.leases.clear();
            ApplyExecutionState();
            Shell_NotifyIconW(NIM_DELETE, &g_nid);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Dark context menu when Windows apps use dark mode (undocumented uxtheme ordinals; ignored if missing).
void AllowDarkMenus() {
    HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ux) return;
    using SetPreferredAppModeFn = int(WINAPI*)(int);
    using FlushMenuThemesFn = void(WINAPI*)();
    auto setMode = reinterpret_cast<SetPreferredAppModeFn>(GetProcAddress(ux, MAKEINTRESOURCEA(135)));
    auto flush = reinterpret_cast<FlushMenuThemesFn>(GetProcAddress(ux, MAKEINTRESOURCEA(136)));
    if (setMode) setMode(1);  // AllowDark
    if (flush) flush();
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    std::wstring mutexName = L"Local\\KeepAwake-" + PipeName().substr(9);
    HANDLE mutex = CreateMutexW(nullptr, TRUE, mutexName.c_str());
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;  // already running

    AllowDarkMenus();
    Gdiplus::GdiplusStartupInput gin;
    ULONG_PTR gtoken = 0;
    Gdiplus::GdiplusStartup(&gtoken, &gin, nullptr);

    DWORD v = 1;
    if (ReadDword(kRegKey, L"KeepScreenOn", &v)) g.keepScreen = v != 0;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"KeepAwakeTrayWindow";
    RegisterClassExW(&wc);
    // A hidden top-level window (not message-only) so broadcasts like TaskbarCreated arrive.
    g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"KeepAwake", WS_POPUP, 0, 0, 0, 0,
                             nullptr, nullptr, inst, nullptr);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    ChangeWindowMessageFilterEx(g_hwnd, g_taskbarCreated, MSGFLT_ALLOW, nullptr);

    BuildIcons();
    AddTrayIcon();
    ApplyExecutionState();  // off: no request held
    std::thread(PipeThread).detach();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_iconOn) DestroyIcon(g_iconOn);
    if (g_iconOff) DestroyIcon(g_iconOff);
    Gdiplus::GdiplusShutdown(gtoken);
    if (mutex) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
    return 0;
}
