// Shared Win32 helpers for Scriptorium.exe and scriptorium-core.exe.
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cwctype>
#include <string>
#include <vector>

namespace app {

inline std::wstring wide(const std::string &s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

inline std::string utf8(const std::wstring &w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

inline std::wstring lowerText(std::wstring s) { for (auto &c : s) c = (wchar_t)towlower(c); return s; }
inline std::wstring joinPath(const std::wstring &a, const std::wstring &b) { return a.empty() ? b : (a.back() == L'\\' || a.back() == L'/') ? a + b : a + L"\\" + b; }
inline std::wstring parentDir(const std::wstring &p) { size_t i = p.find_last_of(L"\\/"); return i == std::wstring::npos ? L"" : p.substr(0, i); }
inline std::wstring fileName(const std::wstring &p) { size_t i = p.find_last_of(L"\\/"); return i == std::wstring::npos ? p : p.substr(i + 1); }
inline bool pathAttr(const std::wstring &p, bool dir) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && ((a & FILE_ATTRIBUTE_DIRECTORY) != 0) == dir; }
inline bool fileExists(const std::wstring &p) { return pathAttr(p, false); }
inline bool dirExists(const std::wstring &p) { return pathAttr(p, true); }

template <class Fn> inline std::wstring winBuf(Fn fn, const std::wstring &fb = {}) {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = fn(buf, (DWORD)std::size(buf));
    return n && n < std::size(buf) ? std::wstring(buf, n) : fb;
}
inline std::wstring fullPath(const std::wstring &p) { return winBuf([&](wchar_t *b, DWORD n) { return GetFullPathNameW(p.c_str(), n, b, nullptr); }, p); }
inline std::wstring envVar(const wchar_t *name) { return winBuf([&](wchar_t *b, DWORD n) { return GetEnvironmentVariableW(name, b, n); }); }
inline std::wstring longPath(const std::wstring &p) { return winBuf([&](wchar_t *b, DWORD n) { return GetLongPathNameW(p.c_str(), b, n); }, p); }
inline std::wstring exePath() { return longPath(winBuf([](wchar_t *b, DWORD n) { return GetModuleFileNameW(nullptr, b, n); })); }
inline std::wstring regStr(const wchar_t *subKey, const wchar_t *value, DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ) {
    wchar_t buf[MAX_PATH * 4]{}; DWORD size = sizeof buf;
    return RegGetValueW(HKEY_CURRENT_USER, subKey, value, flags, nullptr, buf, &size) == ERROR_SUCCESS ? std::wstring(buf) : L"";
}

inline std::string readHandle(HANDLE h) {
    std::string out;
    if (h == INVALID_HANDLE_VALUE) return out;
    char buf[16384];
    for (DWORD got = 0; ReadFile(h, buf, sizeof buf, &got, nullptr) && got;) out.append(buf, got);
    return out;
}

inline std::string readFile(const std::wstring &p, bool *ok = nullptr) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (ok) *ok = h != INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string out = readHandle(h); CloseHandle(h);
    return out;
}

inline bool writeFileAtomic(const std::wstring &p, const std::string &data) {
    std::wstring tmp = p + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(h, data.data(), (DWORD)data.size(), &put, nullptr) && put == data.size();
    CloseHandle(h);
    if (!ok || !MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING)) { DeleteFileW(tmp.c_str()); return false; }
    return true;
}

inline void makeDirs(const std::wstring &p) { if (!p.empty() && !dirExists(p)) { makeDirs(parentDir(p)); CreateDirectoryW(p.c_str(), nullptr); } }

inline std::wstring quoteArg(const std::wstring &a) {
    if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) return a;
    std::wstring q = L"\""; size_t bs = 0;
    for (wchar_t c : a) {
        if (c == L'\\') bs++;
        else if (c == L'"') { q.append(bs * 2 + 1, L'\\'); q += L'"'; bs = 0; }
        else { q.append(bs, L'\\'); q += c; bs = 0; }
    }
    return q.append(bs * 2, L'\\') + L'"';
}

inline std::wstring commandLine(const std::vector<std::wstring> &args) {
    std::wstring cmd; for (const auto &a : args) cmd += (cmd.empty() ? L"" : L" ") + quoteArg(a); return cmd;
}

inline bool processAlive(DWORD pid) {
    if (!pid) return false;
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
    bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT; CloseHandle(h);
    return alive;
}

struct RunResult { bool started = false, timedOut = false; DWORD exitCode = 1; std::string out, err; };

inline HANDLE tempCaptureFile(SECURITY_ATTRIBUTES *sa) {
    wchar_t dir[MAX_PATH], name[MAX_PATH]; GetTempPathW(MAX_PATH, dir);
    return GetTempFileNameW(dir, L"scr", 0, name)
               ? CreateFileW(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr)
               : INVALID_HANDLE_VALUE;
}

inline RunResult runAndCapture(const std::vector<std::wstring> &args, DWORD timeoutMs = INFINITE, bool killOnTimeout = true, bool captureStdout = true) {
    RunResult r; SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    HANDLE out = captureStdout ? tempCaptureFile(&sa) : nul, err = tempCaptureFile(&sa);
    std::wstring cmd = commandLine(args);
    STARTUPINFOW si{sizeof si}; si.dwFlags = STARTF_USESTDHANDLES; si.hStdInput = nul; si.hStdOutput = out; si.hStdError = err;
    PROCESS_INFORMATION pi{};
    if (out != INVALID_HANDLE_VALUE && err != INVALID_HANDLE_VALUE &&
        CreateProcessW(args[0].c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | (killOnTimeout ? 0 : CREATE_NEW_PROCESS_GROUP), nullptr, nullptr, &si, &pi)) {
        r.started = true;
        if (WaitForSingleObject(pi.hProcess, timeoutMs) == WAIT_TIMEOUT) { r.timedOut = true; if (killOnTimeout) { TerminateProcess(pi.hProcess, 1); WaitForSingleObject(pi.hProcess, 1000); } }
        else GetExitCodeProcess(pi.hProcess, &r.exitCode);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
    auto slurp = [](HANDLE h) { if (h == INVALID_HANDLE_VALUE) return std::string(); SetFilePointer(h, 0, nullptr, FILE_BEGIN); return readHandle(h); };
    bool canRead = !r.timedOut || killOnTimeout;
    if (captureStdout) { if (canRead) r.out = slurp(out); if (out != INVALID_HANDLE_VALUE) CloseHandle(out); }
    if (canRead) r.err = slurp(err);
    if (err != INVALID_HANDLE_VALUE) CloseHandle(err);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    return r;
}

}  // namespace app
