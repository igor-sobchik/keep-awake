// Shared between KeepAwake.exe (tray app) and keepawake-cli.exe (CLI + MCP server).
#pragma once
#include <windows.h>
#include <sddl.h>
#include <string>
#include "version.h"

#pragma comment(lib, "advapi32.lib")

// String SID of the user a process runs as ("" on failure).
inline std::wstring ProcessUserSid(HANDLE process) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return L"";
    alignas(TOKEN_USER) BYTE buf[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD len = 0;
    std::wstring out;
    if (GetTokenInformation(token, TokenUser, buf, sizeof(buf), &len)) {
        LPWSTR s = nullptr;
        if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf)->User.Sid, &s)) {
            out = s;
            LocalFree(s);
        }
    }
    CloseHandle(token);
    return out;
}

// Cuts a UTF-8 string to at most maxBytes without splitting a character.
inline void TruncateUtf8(std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return;
    size_t n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    s.resize(n);
}

// One pipe per Windows user. KEEPAWAKE_PIPE overrides it (tests).
inline std::wstring PipeName() {
    wchar_t buf[512];
    DWORD n = GetEnvironmentVariableW(L"KEEPAWAKE_PIPE", buf, 512);
    if (n > 0 && n < 512) return buf;
    wchar_t user[256];
    DWORD len = 256;
    if (!GetUserNameW(user, &len)) wcscpy_s(user, L"user");
    return std::wstring(L"\\\\.\\pipe\\KeepAwake-") + user;
}

// Longest timed period, in minutes (5 hours).
constexpr int kMaxMinutes = 300;

// Longest hold reason, in UTF-8 bytes.
constexpr size_t kMaxReason = 200;

inline std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
