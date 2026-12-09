// Scriptorium.exe - Win32 tray app: shows active recordings/transcriptions, starts new ones via CLI,
// and watches <data>\run state files. Supports --data-dir, --background, --tray, --quit, --probe.

#include "app/json.h"
#include <shellapi.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shobjidl.h>
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace app;

namespace {

constexpr wchar_t kMutexPrefix[] = L"Local\\Scriptorium.App.", kClassPrefix[] = L"Scriptorium.App.", kProbeClass[] = L"Scriptorium.App.Probe";
constexpr wchar_t kShowMsg[] = L"Scriptorium.App.Show", kQuitMsg[] = L"Scriptorium.App.Quit", kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr UINT kTrayId = 1, WM_TRAY = WM_APP + 1, kRowIds = 6, WM_LISTS_LOADED = WM_APP + 2, WM_LAUNCH_DONE = WM_APP + 3, WM_CLEAN_DONE = WM_APP + 4;
constexpr int kClientWidth = 360;
constexpr DWORD kNameTakenExit = 3;
constexpr ULONGLONG kIdleExitMs = 15000, kStaleNoticeMs = 10 * 60 * 1000;
constexpr COLORREF kDarkBg = RGB(32, 32, 32), kDarkEditBg = RGB(45, 45, 45), kDarkText = RGB(240, 240, 240),
                   kDarkMuted = RGB(170, 170, 170), kDarkWarn = RGB(255, 118, 108), kLightWarn = RGB(196, 43, 28);

enum MenuId : UINT {
    ID_SHOW = 100, ID_OPEN_DATA, ID_OPEN_OUTPUT, ID_AUTOSTART, ID_CLEAN_RECORDINGS, ID_CLEAN_RUN, ID_CLEAN_ALL, ID_STOP_ALL, ID_EXIT,
    ID_STOP_FIRST = 1000, ID_EMPTY = 1900, ID_RUNNING_HEADER = 1901,
    ID_NEW_HEADER = 3000, ID_LABEL, ID_TITLE, ID_SOURCE, ID_MIC, ID_OUTPUT_DEVICE, ID_APP, ID_APP_REFRESH, ID_LANG,
    ID_ADVANCED, ID_DIARIZE, ID_SPEAKERS, ID_DURATION, ID_STYLE, ID_START, ID_TRANSCRIBE, ID_CLEAN, ID_FORM_STATUS, ID_ROW_FIRST = 10000,
};
enum TimerId : UINT_PTR { TIMER_PROBE = 1, TIMER_POLL, TIMER_CLEAR_STATUS };
enum class TrayState { Idle, Recording, Working };
enum RowPart { ROW_TITLE = 0, ROW_STATUS = 1, ROW_STOP = 2, ROW_PAUSE = 3, ROW_TEXT = 4 };

struct Paths { std::wstring root, node, cli, dataDir, runDir, outputDir; bool packaged = false; };
struct Row { HWND title = nullptr, status = nullptr, stop = nullptr, pause = nullptr, text = nullptr; bool warn = false; };
struct AppSessionDevice { std::wstring id; bool playing = false; };
struct AppInfo { std::wstring exe, name, title; bool playing = false; std::vector<AppSessionDevice> devices; };
struct Settings { int source = 0; std::wstring outputDevice = L"default", app, mic = L"default", lang = L"ko"; bool advanced = false; };
struct Finished { bool recording = false, ok = false; std::wstring title, error, textPath; };
struct Lists { bool devicesOk = false, appsOk = false; std::vector<std::pair<std::wstring, std::wstring>> mics, outputs; std::wstring defaultMic, defaultOutput, defaultOutputId; std::vector<AppInfo> apps; };
struct LaunchResult { bool recording = false, ok = false, overwrite = false, nameTaken = false, nameRecording = false; std::wstring title, typed, message; std::vector<std::wstring> files; };
struct CleanPart { int count = 0, inUse = 0, failed = 0; double bytes = 0; };
struct CleanResult {
    bool ok = false, preview = false; std::wstring target, message; CleanPart recordings, run;
    int count() const { return recordings.count + run.count; }
    int inUse() const { return recordings.inUse + run.inUse; }
    int failed() const { return recordings.failed + run.failed; }
};

ULONGLONG fileTimeEpochMs(const FILETIME &ft) { ULARGE_INTEGER u{{ft.dwLowDateTime, ft.dwHighDateTime}}; return u.QuadPart > 116444736000000000ULL ? (u.QuadPart - 116444736000000000ULL) / 10000 : 0; }
ULONGLONG nowEpochMs() { FILETIME ft; GetSystemTimeAsFileTime(&ft); return fileTimeEpochMs(ft); }
ULONGLONG parseIsoMs(const std::wstring &s) {
    int y, mo, d, h, mi, sec, ms = 0;
    if (swscanf_s(s.c_str(), L"%d-%d-%dT%d:%d:%d.%dZ", &y, &mo, &d, &h, &mi, &sec, &ms) < 6) return 0;
    SYSTEMTIME st{(WORD)y, (WORD)mo, 0, (WORD)d, (WORD)h, (WORD)mi, (WORD)sec, (WORD)ms}; FILETIME ft;
    return SystemTimeToFileTime(&st, &ft) ? fileTimeEpochMs(ft) : 0;
}
std::wstring clockText(long long s, bool padMin = false) {
    s = std::max(0LL, s); wchar_t buf[32];
    if (s >= 3600) swprintf_s(buf, L"%lld:%02lld:%02lld", s / 3600, (s / 60) % 60, s % 60);
    else swprintf_s(buf, padMin ? L"%02lld:%02lld" : L"%lld:%02lld", s / 60, s % 60);
    return buf;
}

struct Activity {
    std::wstring key, title, phase, appName, lastText;
    bool recording = false, micMuted = false, micSilent = false, appExited = false, stopRequested = false, paused = false, pauseRequested = false;
    DWORD pid = 0; ULONGLONG startedMs = 0, pausedAtMs = 0; double totalSeconds = -1, doneSeconds = 0, pausedMs = 0; int index = 0, count = 1;
    long long recordedSeconds() const {
        if (!startedMs) return 0;
        ULONGLONG now = nowEpochMs();
        return std::max<long long>(0, (long long)(((double)(now - startedMs) - pausedMs - (paused && pausedAtMs && now > pausedAtMs ? (double)(now - pausedAtMs) : 0.0)) / 1000));
    }
    bool live() const { return recording && phase != L"finishing"; }
};

struct App {
    HINSTANCE inst = nullptr; HWND wnd = nullptr, runningHeader = nullptr, emptyLabel = nullptr, lastFocus = nullptr;
    Paths paths; bool resident = false, exitWhenIdle = false, probe = false, trayAdded = false, firstPoll = true, modal = false, darkMode = false;
    std::wstring probeFile, tip = L"Scriptorium", rowsShape = L"\x1", dataDirArg, lastNoticePath;
    UINT taskbarCreated = 0, showMessage = 0, quitMessage = 0, trayIconDpi = 0, fontDpi = 0, pollIntervalMs = 0;
    TrayState trayState = TrayState::Idle; HICON trayIcons[3] = {}; HFONT font = nullptr, boldFont = nullptr; HBRUSH darkBgBrush = nullptr, darkEditBrush = nullptr;
    ULONGLONG idleSince = 0; int scrollY = 0, contentH = 0, viewH = 0;
    std::vector<Activity> activities; std::set<std::wstring> warned; std::vector<std::wstring> menuStopKeys; std::vector<Row> rows;
} g;

struct Form {
    HWND header = nullptr, title = nullptr, source = nullptr, mic = nullptr, output = nullptr, app = nullptr, appRefresh = nullptr, lang = nullptr;
    HWND advanced = nullptr, diarize = nullptr, speakers = nullptr, duration = nullptr, style = nullptr, start = nullptr, transcribe = nullptr, clean = nullptr, status = nullptr;
    std::vector<HWND> labels; std::vector<std::wstring> micIds, outputIds, appExes; std::vector<AppInfo> allApps; std::wstring defaultOutputId; Settings settings;
    bool statusError = false, starting = false, transcribing = false, cleaning = false, listsLoading = false, listsLoaded = false, appsLoaded = false;
} form;

const wchar_t *kLanguages[][2] = {{L"ko", L"한국어"}, {L"en", L"영어"}, {L"ja", L"일본어"}, {L"zh", L"중국어"}, {L"auto", L"자동 감지"}};
const wchar_t *kStyles[][2] = {{L"verbatim", L"원문 그대로"}, {L"clean", L"군더더기 정리"}};
const wchar_t *kSources[] = {L"마이크 + 컴퓨터 소리", L"컴퓨터 소리만", L"마이크만"};

// ---- helpers ----------------------------------------------------------------------------------

UINT windowDpi() { return g.wnd ? GetDpiForWindow(g.wnd) : 96; }
int scaled(int px, UINT dpi) { return MulDiv(px, (int)dpi, 96); }
int S(int px) { return scaled(px, windowDpi()); }
bool busy() { return !g.activities.empty(); }
void move(HWND h, int x, int y, int w, int ht) { SetWindowPos(h, nullptr, x, y, w, ht, SWP_NOZORDER); }
int cbSel(HWND h) { return (int)SendMessageW(h, CB_GETCURSEL, 0, 0); }
void cbAdd(HWND h, const wchar_t *s) { SendMessageW(h, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s)); }
bool checked(HWND h) { return Button_GetCheck(h) == BST_CHECKED; }
bool cliReady() { return fileExists(g.paths.node) && fileExists(g.paths.cli); }

template <class Fn> Fn dynProc(const wchar_t *dll, const char *name) { HMODULE m = LoadLibraryW(dll); return m ? reinterpret_cast<Fn>(GetProcAddress(m, name)) : nullptr; }
template <class T, class Work> void runAsync(UINT msg, Work work) {
    HWND wnd = g.wnd;
    std::thread([wnd, msg, work = std::move(work)] { auto *res = new T(); work(*res); if (!PostMessageW(wnd, msg, 0, reinterpret_cast<LPARAM>(res))) delete res; }).detach();
}
void touchFile(const std::wstring &f) { HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr); if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
int rowPart(UINT id, size_t *row) { if (id < ID_ROW_FIRST) return -1; size_t r = (id - ID_ROW_FIRST) / kRowIds; return r < g.rows.size() ? (*row = r, (int)((id - ID_ROW_FIRST) % kRowIds)) : -1; }
int liveRecordings() { return (int)std::count_if(g.activities.begin(), g.activities.end(), [](const Activity &a) { return a.live(); }); }

std::wstring instanceSuffix(const std::wstring &dataDir) {
    std::wstring d = lowerText(dataDir); while (d.size() > 3 && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
    unsigned long long h = 1469598103934665603ULL; for (wchar_t c : d) { h ^= (unsigned long long)c; h *= 1099511628211ULL; }
    wchar_t buf[17]; swprintf_s(buf, L"%016llx", h); return buf;
}

Paths resolvePaths(const std::wstring &dataDirArg) {
    Paths p; std::wstring exeDir = parentDir(exePath());
    if (fileExists(joinPath(exeDir, L"app\\bin\\scriptorium.js"))) {
        p.packaged = true; p.root = exeDir; p.cli = joinPath(exeDir, L"app\\bin\\scriptorium.js"); p.node = joinPath(exeDir, L"runtime\\node.exe");
    } else {
        for (std::wstring d = exeDir; !d.empty(); d = parentDir(d))
            if (fileExists(joinPath(d, L"bin\\scriptorium.js")) && fileExists(joinPath(d, L"package.json"))) { p.root = d; p.cli = joinPath(d, L"bin\\scriptorium.js"); break; }
        std::wstring bundled = joinPath(p.root, L"runtime\\node.exe");
        p.node = fileExists(bundled) ? bundled : winBuf([](wchar_t *b, DWORD n) { return SearchPathW(nullptr, L"node.exe", nullptr, n, b, nullptr); });
    }
    std::wstring home = envVar(L"SCRIPTORIUM_HOME"), out = envVar(L"SCRIPTORIUM_OUTPUT"),
                 docs = regStr(L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders", L"Personal");
    p.dataDir = !dataDirArg.empty() ? fullPath(dataDirArg) : !home.empty() ? fullPath(home) : joinPath(envVar(L"USERPROFILE"), L".scriptorium");
    p.runDir = joinPath(p.dataDir, L"run");
    p.outputDir = !out.empty() ? fullPath(out) : joinPath(docs.empty() ? joinPath(envVar(L"USERPROFILE"), L"Documents") : docs, L"Scriptorium");
    return p;
}

std::wstring rawText(HWND h) { int n = GetWindowTextLengthW(h); std::wstring s(n, L'\0'); if (n) GetWindowTextW(h, s.data(), n + 1); return s; }
std::wstring windowText(HWND h) { std::wstring s = rawText(h); size_t a = s.find_first_not_of(L" \t\r\n"), b = s.find_last_not_of(L" \t\r\n"); return a == std::wstring::npos ? L"" : s.substr(a, b - a + 1); }
void setTextIfChanged(HWND h, const std::wstring &t) { if (rawText(h) != t) SetWindowTextW(h, t.c_str()); }

std::vector<std::wstring> cliArgs(std::initializer_list<std::wstring> rest) {
    std::vector<std::wstring> a = {g.paths.node, g.paths.cli}; a.insert(a.end(), rest.begin(), rest.end()); a.insert(a.end(), {L"--data-dir", g.paths.dataDir}); return a;
}

std::wstring cliError(const RunResult &r, const std::wstring &fb = L"녹음을 시작하지 못했어요") {
    std::wstring e = wide(r.err);
    if (size_t i = e.rfind(L"scriptorium: "); i != std::wstring::npos) e = e.substr(i + 13);
    if (size_t h = e.find(L"\nRun \"scriptorium help\""); h != std::wstring::npos) e = e.substr(0, h);
    while (!e.empty() && (e.back() == L'\n' || e.back() == L'\r')) e.pop_back();
    return e.empty() ? fb + L" (종료 코드 " + std::to_wstring(r.exitCode) + L")" : e;
}

int modalBox(const std::wstring &text, UINT flags, const wchar_t *cap = L"Scriptorium") {
    g.modal = true; int r = MessageBoxW(g.wnd, text.c_str(), cap, flags | MB_SETFOREGROUND); g.modal = false; return r;
}

// ---- tray icon & dark mode theme --------------------------------------------------------------

HICON makeStateIcon(int sz, TrayState state) {
    HICON base = static_cast<HICON>(LoadImageW(g.inst, MAKEINTRESOURCEW(1), IMAGE_ICON, sz, sz, LR_DEFAULTCOLOR));
    ICONINFO ii{}; if (state == TrayState::Idle || !base || !GetIconInfo(base, &ii)) return base;
    BITMAPINFO bi{}; bi.bmiHeader = {sizeof bi.bmiHeader, sz, -sz, 1, 32, BI_RGB};
    std::vector<uint32_t> px((size_t)sz * sz); HDC dc = GetDC(nullptr);
    bool ok = GetDIBits(dc, ii.hbmColor, 0, sz, px.data(), &bi, DIB_RGB_COLORS) == sz;
    if (ii.hbmColor) DeleteObject(ii.hbmColor); if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (!ok) return (ReleaseDC(nullptr, dc), base);
    const bool rec = state == TrayState::Recording;
    const double fill[3] = {rec ? 229.0 : 37.0, rec ? 57.0 : 122.0, rec ? 53.0 : 245.0};
    const double r = sz * 0.24, ring = std::max(1.0, sz / 16.0), cx = sz - r - ring, cy = sz - r - ring;
    for (int y = 0; y < sz; y++) for (int x = 0; x < sz; x++) {
        double d = std::hypot(x + 0.5 - cx, y + 0.5 - cy), outer = std::clamp(r + ring - d + 0.5, 0.0, 1.0);
        if (outer <= 0) continue;
        double inner = std::clamp(r - d + 0.5, 0.0, 1.0); uint32_t &p = px[(size_t)y * sz + x];
        double a0 = ((p >> 24) & 0xFF) / 255.0, a = outer + a0 * (1 - outer);
        auto ch = [&](int sh, double fc) { return (uint32_t)std::lround((255 * (1 - inner) + fc * inner) * outer + (a0 ? ((p >> sh) & 0xFF) : 0) * (1 - outer)); };
        p = ((uint32_t)std::lround(a * 255) << 24) | (ch(16, fill[0]) << 16) | (ch(8, fill[1]) << 8) | ch(0, fill[2]);
    }
    void *bits = nullptr; HBITMAP color = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0); ReleaseDC(nullptr, dc);
    if (!color) return base;
    memcpy(bits, px.data(), px.size() * 4); HBITMAP mask = CreateBitmap(sz, sz, 1, 1, nullptr);
    ICONINFO out{TRUE, 0, 0, mask, color}; HICON icon = CreateIconIndirect(&out);
    DeleteObject(color); DeleteObject(mask); return icon ? (DestroyIcon(base), icon) : base;
}

NOTIFYICONDATAW makeNid(UINT flags, bool withLook = false) {
    NOTIFYICONDATAW nid{sizeof nid, g.wnd, kTrayId, flags};
    if (withLook) {
        UINT dpi = windowDpi();
        if (dpi != g.trayIconDpi || !g.trayIcons[0]) {
            for (HICON &i : g.trayIcons) if (i) DestroyIcon(i), i = nullptr;
            int sz = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
            for (int k = 0; k < 3; k++) g.trayIcons[k] = makeStateIcon(sz, (TrayState)k);
            g.trayIconDpi = dpi;
        }
        nid.uFlags |= NIF_ICON | NIF_TIP | NIF_SHOWTIP; nid.hIcon = g.trayIcons[(int)g.trayState];
        wcsncpy_s(nid.szTip, g.tip.c_str(), _TRUNCATE);
    }
    return nid;
}

bool addTrayIcon() {
    NOTIFYICONDATAW nid = makeNid(NIF_MESSAGE, true); nid.uCallbackMessage = WM_TRAY;
    if ((g.trayAdded = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE)) { nid.uVersion = NOTIFYICON_VERSION_4; Shell_NotifyIconW(NIM_SETVERSION, &nid); }
    return g.trayAdded;
}
void setTray(TrayState st, const std::wstring &tip) {
    if (st == g.trayState && tip == g.tip && g.trayAdded) return;
    g.trayState = st; g.tip = tip; NOTIFYICONDATAW nid = makeNid(0, true);
    if (Shell_NotifyIconW(NIM_MODIFY, &nid)) g.trayAdded = true; else addTrayIcon();
}
void notify(const std::wstring &title, const std::wstring &text, bool warn = false) {
    NOTIFYICONDATAW nid = makeNid(NIF_INFO); wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(nid.szInfo, text.empty() ? L" " : text.c_str(), _TRUNCATE);
    nid.dwInfoFlags = (warn ? NIIF_WARNING : NIIF_INFO) | NIIF_RESPECT_QUIET_TIME; Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void setWindowThemeDyn(HWND h, const wchar_t *a, const wchar_t *b) { static auto fn = dynProc<HRESULT(WINAPI *)(HWND, LPCWSTR, LPCWSTR)>(L"uxtheme.dll", "SetWindowTheme"); if (fn && h) fn(h, a, b); }

void applyControlTheme(HWND h) {
    if (!h) return;
    wchar_t cls[32]{}; GetClassNameW(h, cls, (int)std::size(cls));
    if (_wcsicmp(cls, L"BUTTON") == 0) {
        DWORD t = (DWORD)GetWindowLongPtrW(h, GWL_STYLE) & BS_TYPEMASK; bool chk = t == BS_AUTOCHECKBOX || t == BS_CHECKBOX;
        setWindowThemeDyn(h, g.darkMode ? (chk ? L"" : L"DarkMode_Explorer") : nullptr, g.darkMode && chk ? L"" : nullptr);
    } else if (_wcsicmp(cls, L"COMBOBOX") == 0) setWindowThemeDyn(h, g.darkMode ? L"DarkMode_CFD" : nullptr, nullptr);
    else if (_wcsicmp(cls, L"EDIT") == 0) setWindowThemeDyn(h, g.darkMode ? L"DarkMode_Explorer" : nullptr, nullptr);
}

void applyTheme() {
    DWORD light = 1, sz = sizeof light;
    g.darkMode = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &sz) == ERROR_SUCCESS && light == 0;
    if (g.darkMode) { if (!g.darkBgBrush) g.darkBgBrush = CreateSolidBrush(kDarkBg); if (!g.darkEditBrush) g.darkEditBrush = CreateSolidBrush(kDarkEditBg); }
    if (!g.wnd) return;
    static auto dwm = dynProc<HRESULT(WINAPI *)(HWND, DWORD, LPCVOID, DWORD)>(L"dwmapi.dll", "DwmSetWindowAttribute");
    if (dwm) { BOOL d = g.darkMode; if (FAILED(dwm(g.wnd, 20, &d, sizeof d))) dwm(g.wnd, 19, &d, sizeof d); }
    setWindowThemeDyn(g.wnd, g.darkMode ? L"DarkMode_Explorer" : nullptr, nullptr);
    for (HWND c = GetWindow(g.wnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) applyControlTheme(c);
    RedrawWindow(g.wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
}

// ---- window layout & activity rows ------------------------------------------------------------

int layoutForm(int m, int y, int w); void requestLists(); void poll();

void ensureFonts() {
    UINT dpi = windowDpi(); if (g.font && g.fontDpi == dpi) return;
    if (g.font) DeleteObject(g.font); if (g.boldFont) DeleteObject(g.boldFont);
    NONCLIENTMETRICSW ncm{sizeof ncm}; SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, dpi);
    g.font = CreateFontIndirectW(&ncm.lfMessageFont); LOGFONTW b = ncm.lfMessageFont; b.lfWeight = FW_SEMIBOLD;
    g.boldFont = CreateFontIndirectW(&b); g.fontDpi = dpi;
}

HWND makeChild(const wchar_t *cls, const wchar_t *text, DWORD style, UINT id, HFONT font = nullptr, DWORD ex = 0) {
    HWND h = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, g.wnd, reinterpret_cast<HMENU>(static_cast<UINT_PTR>(id)), g.inst, nullptr);
    SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font ? font : g.font), FALSE); applyControlTheme(h); return h;
}
HWND makeLabel(const wchar_t *t, UINT id, DWORD extra = 0, bool bold = false) { return makeChild(L"STATIC", t, SS_LEFT | SS_NOPREFIX | extra, id, bold ? g.boldFont : g.font); }
HWND makeBtn(const wchar_t *t, UINT id, DWORD style = BS_PUSHBUTTON) { return makeChild(L"BUTTON", t, style | WS_TABSTOP, id); }
void restoreFocus() { HWND h = g.lastFocus; if (!h || !IsWindow(h) || !IsChild(g.wnd, h) || !IsWindowVisible(h) || !IsWindowEnabled(h)) h = form.title; if (h) SetFocus(h); }

std::wstring statusText(const Activity &a, bool *warn) {
    *warn = false;
    if (a.recording) {
        if (a.phase == L"finishing") return L"녹음 끝 · 전사 마무리 중…";
        std::wstring c = clockText(a.recordedSeconds(), true), s = L"녹음 중 " + c;
        if (a.stopRequested) return L"녹음 " + c + L" · 정지하는 중…";
        if (a.paused) return L"일시 정지됨 " + c;
        if (a.micMuted) return (*warn = true, s + L" · 마이크가 음소거돼 있어요");
        if (a.micSilent) return (*warn = true, s + L" · 마이크 신호가 없어요");
        if (a.appExited) return (*warn = true, s + L" · " + a.appName + L" 종료됨");
        return a.appName.empty() ? s : s + L" · " + a.appName;
    }
    std::wstring s = a.phase == L"finishing" ? L"마무리 중…"
                   : a.totalSeconds > 0 ? L"파일 전사 " + std::to_wstring((int)std::lround(100.0 * std::min(a.doneSeconds, a.totalSeconds) / a.totalSeconds)) +
                                              L"% (" + clockText((long long)a.doneSeconds) + L" / " + clockText((long long)a.totalSeconds) + L")"
                                        : L"파일 전사 준비 중…";
    return a.count > 1 ? s + L" · 파일 " + std::to_wstring(a.index + 1) + L"/" + std::to_wstring(a.count) : s;
}

int layout() {
    ensureFonts(); RECT rc; GetClientRect(g.wnd, &rc);
    const int m = S(14), w = rc.right - rc.left - 2 * m, stopW = S(52), pauseW = S(72), btnH = S(26), lineH = S(19), gap = S(6);
    int y = m - g.scrollY;
    if (g.runningHeader) { move(g.runningHeader, m, y, w, S(20)); y += S(24); }
    if (g.rows.empty()) { if (g.emptyLabel) move(g.emptyLabel, m, y, w, S(20)); y += S(26); }
    for (const Row &r : g.rows) {
        int bw = (r.stop ? stopW : 0) + (r.pause ? pauseW + gap : 0), tw = bw ? w - bw - S(8) : w, by = y + (2 * lineH - btnH) / 2;
        move(r.title, m, y, tw, lineH); move(r.status, m, y + lineH, tw, lineH);
        if (r.stop) move(r.stop, m + w - stopW, by, stopW, btnH);
        if (r.pause) move(r.pause, m + w - stopW - gap - pauseW, by, pauseW, btnH);
        y += 2 * lineH; if (r.text) { move(r.text, m, y + S(3), w, lineH); y += lineH + S(3); } y += S(10);
    }
    return layoutForm(m, y + (g.rows.empty() ? S(6) : S(2)), w) + g.scrollY + m;
}

void updateScrollBar() {
    bool need = g.contentH > g.viewH && g.viewH > 0; DWORD st = (DWORD)GetWindowLongPtrW(g.wnd, GWL_STYLE);
    if (need != ((st & WS_VSCROLL) != 0)) {
        SetWindowLongPtrW(g.wnd, GWL_STYLE, need ? (st | WS_VSCROLL) : (st & ~WS_VSCROLL));
        SetWindowPos(g.wnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    if (need) { SCROLLINFO si{sizeof si, SIF_RANGE | SIF_PAGE | SIF_POS, 0, std::max(0, g.contentH - 1), (UINT)std::max(1, g.viewH), g.scrollY}; SetScrollInfo(g.wnd, SB_VERT, &si, TRUE); }
}

void scrollTo(int y) {
    int next = std::clamp(y, 0, std::max(0, g.contentH - g.viewH)); if (next == g.scrollY) return;
    g.scrollY = next; layout(); updateScrollBar();
    RedrawWindow(g.wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

void fitWindow() {
    UINT dpi = windowDpi(); RECT wr, want{0, 0, scaled(kClientWidth, dpi), 100}; GetWindowRect(g.wnd, &wr);
    MONITORINFO mi{sizeof mi}; GetMonitorInfoW(MonitorFromWindow(g.wnd, MONITOR_DEFAULTTONEAREST), &mi);
    AdjustWindowRectExForDpi(&want, (DWORD)GetWindowLongPtrW(g.wnd, GWL_STYLE) & ~WS_VSCROLL, FALSE, (DWORD)GetWindowLongPtrW(g.wnd, GWL_EXSTYLE), dpi);
    int baseW = want.right - want.left, extraH = (want.bottom - want.top) - 100;
    if (wr.right - wr.left != baseW) SetWindowPos(g.wnd, nullptr, 0, 0, baseW, wr.bottom - wr.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    int contentH = layout(), maxClientH = std::max(S(240), std::max(S(300), (int)(mi.rcWork.bottom - mi.rcWork.top) - S(24)) - extraH);
    bool needScroll = contentH > maxClientH; g.contentH = contentH; g.viewH = needScroll ? maxClientH : contentH;
    g.scrollY = needScroll ? std::clamp(g.scrollY, 0, std::max(0, contentH - g.viewH)) : 0; updateScrollBar();
    GetWindowRect(g.wnd, &wr); int fw = baseW + (needScroll ? GetSystemMetricsForDpi(SM_CXVSCROLL, dpi) : 0), h = g.viewH + extraH;
    int top = std::clamp<int>(wr.bottom - h, mi.rcWork.top, std::max<int>(mi.rcWork.top, mi.rcWork.bottom - h));
    if (wr.bottom - wr.top != h || wr.right - wr.left != fw || wr.top != top) SetWindowPos(g.wnd, nullptr, wr.left, top, fw, h, SWP_NOZORDER | SWP_NOACTIVATE);
    g.contentH = layout(); updateScrollBar();
    RedrawWindow(g.wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

void refreshRows() {
    ensureFonts(); std::wstring shape;
    for (const Activity &a : g.activities) shape += a.key + (a.live() && !a.stopRequested ? L"|s;" : L"|;");
    if (!g.runningHeader) { g.runningHeader = makeLabel(L"진행 중", ID_RUNNING_HEADER, 0, true); g.emptyLabel = makeLabel(L"진행 중인 작업이 없어요", ID_EMPTY); }
    if (shape != g.rowsShape) {
        HWND focus = GetFocus(); bool rowHadFocus = false;
        for (Row &r : g.rows) { rowHadFocus |= focus && (focus == r.stop || focus == r.pause); for (HWND h : {r.title, r.status, r.stop, r.pause, r.text}) if (h) DestroyWindow(h); }
        g.rows.clear();
        for (size_t i = 0; i < g.activities.size(); i++) {
            const Activity &a = g.activities[i]; UINT base = ID_ROW_FIRST + (UINT)i * kRowIds;
            Row r{makeLabel(a.title.c_str(), base, SS_ENDELLIPSIS, true), makeLabel(L"", base + 1, SS_ENDELLIPSIS)};
            if (a.live() && !a.stopRequested) { r.pause = makeBtn(L"일시 정지", base + ROW_PAUSE); r.stop = makeBtn(L"정지", base + ROW_STOP); r.text = makeLabel(L"", base + ROW_TEXT, SS_ENDELLIPSIS); }
            g.rows.push_back(r);
        }
        ShowWindow(g.emptyLabel, g.rows.empty() ? SW_SHOW : SW_HIDE); g.rowsShape = shape;
        if (rowHadFocus) restoreFocus(); fitWindow();
    }
    for (size_t i = 0; i < g.rows.size(); i++) {
        bool warn = false; const Activity &a = g.activities[i];
        setTextIfChanged(g.rows[i].title, a.title.empty() ? L"(제목 없음)" : a.title);
        setTextIfChanged(g.rows[i].status, statusText(a, &warn));
        if (g.rows[i].pause) setTextIfChanged(g.rows[i].pause, a.pauseRequested ? L"재개" : L"일시 정지");
        if (g.rows[i].text) setTextIfChanged(g.rows[i].text, a.lastText.empty() ? L"전사된 문장이 여기에 나와요" : L"“" + a.lastText + L"”");
        if (warn != g.rows[i].warn) { g.rows[i].warn = warn; InvalidateRect(g.rows[i].status, nullptr, TRUE); }
    }
}

void showWindow() {
    if (!IsWindowVisible(g.wnd)) {
        RECT wr; GetWindowRect(g.wnd, &wr); MONITORINFO mi{sizeof mi}; HWND tb = FindWindowW(L"Shell_TrayWnd", nullptr);
        GetMonitorInfoW(MonitorFromWindow(tb ? tb : g.wnd, MONITOR_DEFAULTTOPRIMARY), &mi); int m = S(12);
        SetWindowPos(g.wnd, nullptr, mi.rcWork.right - (wr.right - wr.left) - m, mi.rcWork.bottom - (wr.bottom - wr.top) - m, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        requestLists();
    }
    ShowWindow(g.wnd, SW_SHOW); if (IsIconic(g.wnd)) ShowWindow(g.wnd, SW_RESTORE); SetForegroundWindow(g.wnd); g.idleSince = 0; poll();
}

void openFolder(const std::wstring &dir) { makeDirs(dir); ShellExecuteW(g.wnd, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

// ---- form, settings & device/app lists --------------------------------------------------------

std::wstring settingsPath() { return joinPath(g.paths.dataDir, L"gui.json"); }
void loadSettings() {
    bool ok = false; Json j; if (!parseJson(readFile(settingsPath(), &ok), j) || !ok || j.type != Json::Object) return;
    Settings &s = form.settings; s.source = std::clamp((int)j.number(L"source", 0), 0, 2);
    s.outputDevice = j.text(L"outputDevice", L"default"); if (s.outputDevice.empty()) s.outputDevice = L"default";
    s.app = j.text(L"app"); s.mic = j.text(L"mic", L"default"); s.lang = j.text(L"lang", L"ko"); s.advanced = j.flag(L"advanced");
}
void saveSettings() {
    const Settings &s = form.settings; makeDirs(g.paths.dataDir);
    writeFileAtomic(settingsPath(), JObj().num("source", s.source).str("outputDevice", s.outputDevice).str("app", s.app).str("mic", s.mic).str("lang", s.lang).flag("advanced", s.advanced).done() + "\n");
}
void setFormStatus(const std::wstring &t, bool err) { form.statusError = err; SetWindowTextW(form.status, t.c_str()); InvalidateRect(form.status, nullptr, TRUE); KillTimer(g.wnd, TIMER_CLEAR_STATUS); fitWindow(); }

void updateFormEnabled() {
    int src = cbSel(form.source);
    EnableWindow(form.mic, src != 1); EnableWindow(form.output, src != 2); EnableWindow(form.app, src != 2);
    EnableWindow(form.appRefresh, src != 2 && !form.listsLoading); EnableWindow(form.start, !form.starting);
    EnableWindow(form.clean, !form.cleaning); if (form.transcribe) EnableWindow(form.transcribe, !form.transcribing);
}

int fillCombo(HWND cb, std::vector<std::wstring> &ids, const std::wstring &defId, const std::wstring &defLabel,
              const std::vector<std::pair<std::wstring, std::wstring>> &items, const std::wstring &current, bool icase = false, const wchar_t *missingSuffix = nullptr) {
    SendMessageW(cb, CB_RESETCONTENT, 0, 0); ids = {defId}; cbAdd(cb, defLabel.c_str()); int sel = 0;
    auto add = [&](const std::wstring &id, const std::wstring &lbl) {
        cbAdd(cb, lbl.c_str());
        if (!current.empty() && (icase ? lowerText(id) == lowerText(current) : id == current)) sel = (int)ids.size();
        ids.push_back(id);
    };
    for (const auto &[id, lbl] : items) add(id, lbl);
    if (missingSuffix && !current.empty() && sel == 0) add(current, current + missingSuffix);
    return (SendMessageW(cb, CB_SETCURSEL, sel, 0), sel);
}

void createForm() {
    ensureFonts();
    auto lbl = [](const wchar_t *t) { form.labels.push_back(makeLabel(t, ID_LABEL, SS_CENTERIMAGE)); };
    auto edit = [](UINT id, const wchar_t *cue, DWORD extra = 0) {
        HWND h = makeChild(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | extra, id, g.font, WS_EX_CLIENTEDGE);
        SendMessageW(h, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue)); return h;
    };
    auto combo = [](UINT id) { return makeChild(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, id); };

    form.header = makeLabel(L"새 녹음 (또는 파일 끌어다 놓기)", ID_NEW_HEADER, 0, true);
    lbl(L"제목"); form.title = edit(ID_TITLE, L"비워두면 날짜와 시간");
    lbl(L"소리"); form.source = combo(ID_SOURCE); for (const wchar_t *s : kSources) cbAdd(form.source, s);
    lbl(L"마이크"); form.mic = combo(ID_MIC); fillCombo(form.mic, form.micIds, L"default", L"기본 마이크", {}, L"");
    lbl(L"스피커"); form.output = combo(ID_OUTPUT_DEVICE); fillCombo(form.output, form.outputIds, L"default", L"기본 스피커", {}, L"");
    lbl(L"프로그램"); form.app = combo(ID_APP); form.appRefresh = makeBtn(L"새로고침", ID_APP_REFRESH);
    fillCombo(form.app, form.appExes, L"", L"모든 프로그램", {}, form.settings.app, true, L" (실행 중이 아님)");
    lbl(L"언어"); form.lang = combo(ID_LANG); for (auto &l : kLanguages) cbAdd(form.lang, l[1]);
    form.advanced = makeBtn(L"고급 설정", ID_ADVANCED, BS_AUTOCHECKBOX); form.diarize = makeBtn(L"화자 분리", ID_DIARIZE, BS_AUTOCHECKBOX);
    lbl(L"화자 수"); form.speakers = edit(ID_SPEAKERS, L"자동", ES_NUMBER);
    lbl(L"시간 제한"); form.duration = edit(ID_DURATION, L"없음 (예: 50m, 1h30m)");
    lbl(L"전사 문체"); form.style = combo(ID_STYLE); for (auto &st : kStyles) cbAdd(form.style, st[1]);
    SendMessageW(form.style, CB_SETCURSEL, 0, 0);
    form.start = makeBtn(L"녹음 시작", ID_START, BS_DEFPUSHBUTTON); form.transcribe = makeBtn(L"파일 전사…", ID_TRANSCRIBE);
    form.clean = makeBtn(L"정리…", ID_CLEAN); form.status = makeLabel(L"", ID_FORM_STATUS);

    const Settings &s = form.settings; SendMessageW(form.source, CB_SETCURSEL, s.source, 0);
    int lang = 0; for (int i = 0; i < (int)std::size(kLanguages); i++) if (s.lang == kLanguages[i][0]) lang = i;
    SendMessageW(form.lang, CB_SETCURSEL, lang, 0); Button_SetCheck(form.advanced, s.advanced ? BST_CHECKED : BST_UNCHECKED); updateFormEnabled();
}

int layoutForm(int m, int y, int w) {
    if (!form.header) return y;
    const int labelW = S(68), fx = m + labelW, fw0 = w - labelW, rowH = S(26), gap = S(6);
    move(form.header, m, y, w, S(20)); y += S(26); bool adv = checked(form.advanced);
    HWND fields[] = {form.title, form.source, form.mic, form.output, form.app, form.lang}; constexpr int kF = (int)std::size(fields);
    for (int i = 0; i < kF; i++) {
        move(form.labels[i], m, y, labelW - S(6), rowH); int fw = fw0;
        if (fields[i] == form.app) { int rw = S(72); fw -= rw + gap; move(form.appRefresh, fx + fw + gap, y, rw, rowH); }
        move(fields[i], fx, y, fw, fields[i] == form.title ? rowH : S(240)); y += rowH + gap;
    }
    move(form.advanced, fx, y, fw0, S(22)); y += S(22) + gap; ShowWindow(form.diarize, adv ? SW_SHOW : SW_HIDE);
    if (adv) { move(form.diarize, fx, y, fw0, S(22)); y += S(22) + gap; }
    HWND extra[] = {form.speakers, form.duration, form.style};
    for (int i = 0; i < 3; i++) {
        bool show = adv && (i != 0 || checked(form.diarize));
        ShowWindow(form.labels[kF + i], show ? SW_SHOW : SW_HIDE); ShowWindow(extra[i], show ? SW_SHOW : SW_HIDE);
        if (!show) continue;
        move(form.labels[kF + i], m, y, labelW - S(6), rowH); move(extra[i], fx, y, i == 0 ? S(80) : fw0, i == 2 ? S(160) : rowH); y += rowH + gap;
    }
    y += S(4); const int startW = S(104), transW = S(96), cleanW = S(64), startH = S(30);
    move(form.clean, m, y, cleanW, startH); move(form.transcribe, m + cleanW + gap, y, transW, startH); move(form.start, m + w - startW, y, startW, startH); y += startH;
    if (GetWindowTextLengthW(form.status)) {
        std::wstring text = windowText(form.status); HDC dc = GetDC(form.status); HGDIOBJ old = SelectObject(dc, g.font);
        RECT r{0, 0, w, 0}; DrawTextW(dc, text.c_str(), -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, old); ReleaseDC(form.status, dc); int h = std::min<int>(r.bottom, S(120));
        move(form.status, m, y + S(8), w, h); ShowWindow(form.status, SW_SHOW); y += S(8) + h;
    } else ShowWindow(form.status, SW_HIDE);
    return y;
}

std::wstring selectedOutputId() { int c = cbSel(form.output); return c >= 0 && c < (int)form.outputIds.size() ? form.outputIds[c] : L"default"; }

void updateAppsForSelectedSpeaker(bool keepMissing) {
    std::wstring id = selectedOutputId(), targetDev = (id.empty() || id == L"default") ? form.defaultOutputId : id;
    std::vector<AppInfo> filtered;
    for (const AppInfo &a : form.allApps) {
        bool matched = a.devices.empty(), playingOnDev = a.devices.empty() && a.playing;
        if (!targetDev.empty() && !a.devices.empty())
            for (const AppSessionDevice &d : a.devices) if (d.id == targetDev) { matched = true; playingOnDev |= d.playing; }
        if (!matched) continue;
        std::wstring key = lowerText(a.exe);
        auto it = std::find_if(filtered.begin(), filtered.end(), [&](const AppInfo &c) { return lowerText(c.exe) == key; });
        if (it == filtered.end()) filtered.push_back({a.exe, a.name, a.title, playingOnDev, {}});
        else if ((playingOnDev && !it->playing) || (playingOnDev == it->playing && it->title.empty() && !a.title.empty())) *it = {a.exe, a.name, a.title, playingOnDev, {}};
    }
    std::sort(filtered.begin(), filtered.end(), [](const AppInfo &a, const AppInfo &b) { return a.playing != b.playing ? a.playing > b.playing : _wcsicmp(a.name.c_str(), b.name.c_str()) < 0; });
    std::vector<std::pair<std::wstring, std::wstring>> items;
    for (const AppInfo &c : filtered) {
        std::wstring lbl = c.name.empty() ? c.exe : c.name;
        if (!c.title.empty() && c.title != lbl) lbl += L" — " + c.title;
        items.emplace_back(c.exe, c.playing ? lbl : lbl + L" (소리 없음)");
    }
    int cur = cbSel(form.app); std::wstring current = form.appsLoaded && cur >= 0 && cur < (int)form.appExes.size() ? form.appExes[cur] : form.settings.app;
    fillCombo(form.app, form.appExes, L"", L"모든 프로그램", items, current, true, keepMissing ? L" (실행 중이 아님)" : nullptr);
    form.appsLoaded = form.appsLoaded || !items.empty() || form.listsLoaded;
}

void requestLists() {
    if (form.listsLoading || !cliReady()) return;
    form.listsLoading = true; if (form.appRefresh) EnableWindow(form.appRefresh, FALSE);
    auto args = cliArgs({L"devices"});
    runAsync<Lists>(WM_LISTS_LOADED, [args](Lists &lists) {
        RunResult d = runAndCapture(args, 30000); Json j; if (d.exitCode != 0 || !parseJson(d.out, j)) return;
        if (const Json *audio = j.get(L"audio"); audio && audio->type == Json::Array) {
            lists.devicesOk = true;
            for (const Json &dev : audio->arr) {
                std::wstring id = dev.text(L"id"), name = dev.text(L"name");
                if (dev.flag(L"input")) { if (dev.flag(L"default")) lists.defaultMic = name; lists.mics.emplace_back(id, name + (dev.flag(L"muted") ? L" (음소거됨)" : L"")); }
                else if (dev.flag(L"output")) { if (dev.flag(L"default")) { lists.defaultOutput = name; lists.defaultOutputId = id; } lists.outputs.emplace_back(id, name); }
            }
        }
        if (const Json *apps = j.get(L"apps"); apps && apps->type == Json::Array) {
            lists.appsOk = true;
            for (const Json &app : apps->arr) {
                AppInfo info{app.text(L"exe"), app.text(L"name"), app.text(L"title"), app.flag(L"playing"), {}};
                if (info.exe.empty()) continue;
                if (info.name.empty()) info.name = info.exe;
                if (const Json *devs = app.get(L"devices"); devs && devs->type == Json::Array)
                    for (const Json &sd : devs->arr) if (std::wstring id = sd.text(L"id"); !id.empty()) info.devices.push_back({id, sd.flag(L"playing")});
                lists.apps.push_back(std::move(info));
            }
        }
    });
}

void applyLists(std::unique_ptr<Lists> lists) {
    form.listsLoading = false; bool first = !form.listsLoaded, outputKept = true;
    if (lists->devicesOk) {
        int mc = std::max(0, cbSel(form.mic));
        std::wstring curMic = first ? form.settings.mic : (mc < (int)form.micIds.size() ? form.micIds[mc] : L"default"), curOut = first ? form.settings.outputDevice : selectedOutputId();
        form.listsLoaded = true; form.defaultOutputId = lists->defaultOutputId;
        fillCombo(form.mic, form.micIds, L"default", lists->defaultMic.empty() ? L"기본 마이크" : L"기본 마이크 (" + lists->defaultMic + L")", lists->mics, curMic);
        outputKept = curOut == L"default" || fillCombo(form.output, form.outputIds, L"default", lists->defaultOutput.empty() ? L"기본 스피커" : L"기본 스피커 (" + lists->defaultOutput + L")", lists->outputs, curOut) != 0;
    }
    if (lists->appsOk) form.allApps = std::move(lists->apps);
    if (lists->appsOk || lists->devicesOk) updateAppsForSelectedSpeaker(outputKept);
    updateFormEnabled();
}

// ---- starting recordings & file transcriptions ------------------------------------------------

bool appendCommonArgs(std::vector<std::wstring> &args, bool overwrite, int &langSel, bool &adv) {
    if (!cliReady()) {
        std::wstring what = !fileExists(g.paths.node) ? (g.paths.node.empty() ? L"node.exe (PATH에 없음)" : g.paths.node) : g.paths.cli;
        return (setFormStatus(L"Scriptorium 명령줄 도구를 찾지 못했어요: " + what, true), false);
    }
    langSel = std::clamp(cbSel(form.lang), 0, (int)std::size(kLanguages) - 1); adv = checked(form.advanced);
    bool diarize = adv && checked(form.diarize);
    std::wstring speakers = diarize ? windowText(form.speakers) : L"";
    int styleSel = adv ? std::clamp(cbSel(form.style), 0, (int)std::size(kStyles) - 1) : 0;
    if (!speakers.empty() && _wtoi(speakers.c_str()) < 2) return (setFormStatus(L"화자 수는 2 이상의 숫자로 적거나 비워 주세요.", true), false);
    args.insert(args.end(), {L"--data-dir", g.paths.dataDir, L"--lang", kLanguages[langSel][0]});
    if (overwrite) args.push_back(L"--overwrite"); if (diarize) args.push_back(L"--diarize");
    if (!speakers.empty()) args.insert(args.end(), {L"--speakers", speakers});
    if (styleSel > 0) args.insert(args.end(), {L"--style", kStyles[styleSel][0]});
    return true;
}

void runCliLaunch(const std::vector<std::wstring> &args, DWORD timeoutMs, bool rec, const wchar_t *fb, LaunchResult &res) {
    RunResult r = runAndCapture(args, timeoutMs, rec, rec);
    if (!r.started) res.message = L"node.exe를 실행하지 못했어요";
    else if ((!rec && r.timedOut) || r.exitCode == 0) {
        res.ok = true;
        if (rec) if (Json j; parseJson(r.out, j) && j.type == Json::Object && !j.text(L"title").empty()) res.title = j.text(L"title");
    } else {
        res.message = cliError(r, fb); res.nameTaken = r.exitCode == kNameTakenExit;
        res.nameRecording = res.message.find(L"being recorded now") != std::wstring::npos;
    }
}

void startRecording(bool overwrite = false) {
    if (form.starting) return;
    std::vector<std::wstring> args = {g.paths.node, g.paths.cli, L"record", L"--detach"}; int langSel = 0; bool adv = false;
    if (!appendCommonArgs(args, overwrite, langSel, adv)) return;
    std::wstring typed = windowText(form.title), duration = adv ? windowText(form.duration) : L"";
    int src = std::max(0, cbSel(form.source)), ms = std::max(0, cbSel(form.mic)), as = std::max(0, cbSel(form.app));
    std::wstring micId = form.listsLoaded && ms < (int)form.micIds.size() ? form.micIds[ms] : form.settings.mic,
                 outId = form.listsLoaded ? selectedOutputId() : form.settings.outputDevice, appExe = as < (int)form.appExes.size() ? form.appExes[as] : L"";
    if (!typed.empty()) args.insert(args.end(), {L"--title", typed});
    args.insert(args.end(), {L"--mic", src == 1 ? L"none" : micId});
    if (src == 2) args.push_back(L"--no-system");
    else { if (!outId.empty() && outId != L"default") args.insert(args.end(), {L"--output-device", outId}); if (!appExe.empty()) args.insert(args.end(), {L"--app", appExe}); }
    if (!duration.empty()) args.insert(args.end(), {L"--duration", duration});
    form.settings = {src, outId, appExe, micId, kLanguages[langSel][0], adv}; saveSettings();
    form.starting = true; updateFormEnabled(); setFormStatus(L"녹음을 준비하는 중… (음성 인식 모델을 불러오느라 몇 초 걸려요)", false);
    runAsync<LaunchResult>(WM_LAUNCH_DONE, [args, typed, overwrite](LaunchResult &res) {
        res.recording = true; res.title = res.typed = typed; res.overwrite = overwrite;
        runCliLaunch(args, 120000, true, L"녹음을 시작하지 못했어요", res);
    });
}

void startTranscribeFiles(const std::vector<std::wstring> &files, bool overwrite = false) {
    if (files.empty() || form.transcribing) return;
    std::vector<std::wstring> args = {g.paths.node, g.paths.cli, L"transcribe"}; args.insert(args.end(), files.begin(), files.end());
    int langSel = 0; bool adv = false; if (!appendCommonArgs(args, overwrite, langSel, adv)) return;
    form.transcribing = true; updateFormEnabled();
    setFormStatus(files.size() == 1 ? L"'" + fileName(files[0]) + L"' 파일 전사를 시작하는 중…" : L"파일 " + std::to_wstring(files.size()) + L"개 전사를 시작하는 중…", false);
    runAsync<LaunchResult>(WM_LAUNCH_DONE, [args, files, overwrite](LaunchResult &res) {
        res.files = files; res.overwrite = overwrite;
        runCliLaunch(args, 1500, false, L"파일 전사를 시작하지 못했어요", res);
    });
}

void onLaunchDone(std::unique_ptr<LaunchResult> res) {
    (res->recording ? form.starting : form.transcribing) = false; updateFormEnabled();
    auto focusTitle = [] { SetFocus(form.title); SendMessageW(form.title, EM_SETSEL, 0, -1); };
    if (res->ok) {
        if (res->recording && windowText(form.title) == res->typed) SetWindowTextW(form.title, L"");
        setFormStatus(res->recording ? L"'" + res->title + L"' 녹음을 시작했어요"
                      : res->files.size() == 1 ? L"'" + fileName(res->files[0]) + L"' 전사를 시작했어요"
                                               : L"파일 " + std::to_wstring(res->files.size()) + L"개 전사를 시작했어요", false);
        SetTimer(g.wnd, TIMER_CLEAR_STATUS, 6000, nullptr);
    } else if (res->nameTaken && res->nameRecording) {
        setFormStatus(res->recording ? L"'" + res->typed + L"' 제목으로 녹음하고 있어요. 다른 제목을 적어 주세요." : L"같은 이름으로 진행 중인 작업이 있어 전사를 시작하지 못했어요.", true);
        if (res->recording) focusTitle();
    } else if (res->nameTaken && !res->overwrite) {
        setFormStatus(L"", false);
        std::wstring q = res->recording
            ? L"'" + res->typed + L"' 녹음이 이미 있어요.\n\n덮어쓰면 이전 녹음 파일(.wav)과 전사본(.txt)이 새 녹음으로 바뀌어요.\n\n예: 덮어쓰고 녹음 시작\n아니요: 제목 바꾸기"
            : L"같은 이름의 전사본(.txt) 파일이 이미 있어요.\n\n기존 전사본을 덮어쓰고 파일 전사를 시작할까요?";
        if (modalBox(q, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2, res->recording ? L"Scriptorium" : L"Scriptorium 파일 전사") == IDYES) {
            if (res->recording) { if (windowText(form.title) == res->typed) startRecording(true); } else startTranscribeFiles(res->files, true);
            return;
        }
        setFormStatus(res->recording ? L"다른 제목을 적어 주세요." : L"전사를 취소했어요.", res->recording);
        if (res->recording) focusTitle(); else SetTimer(g.wnd, TIMER_CLEAR_STATUS, 4000, nullptr);
    } else if (!res->recording && res->message.rfind(L"Empty file (0 bytes)", 0) == 0) {
        setFormStatus(L"빈 파일(0바이트)이라 전사할 수 없어요. 파일이 끝까지 저장·동기화됐는지 확인해 주세요.", true);
    } else setFormStatus(res->message, true);
    poll();
}

void pickTranscribeFiles() {
    if (form.transcribing) return;
    std::vector<wchar_t> buf(32768, L'\0'); OPENFILENAMEW ofn{sizeof ofn, g.wnd};
    ofn.lpstrFilter = L"오디오·비디오 파일\0*.m4a;*.mp3;*.wav;*.mp4;*.mkv;*.mov;*.flac;*.aac;*.ogg;*.wma;*.webm;*.avi;*.wmv;*.opus\0모든 파일 (*.*)\0*.*\0";
    ofn.lpstrFile = buf.data(); ofn.nMaxFile = (DWORD)buf.size(); ofn.lpstrTitle = L"전사할 오디오·비디오 파일 선택";
    ofn.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    g.modal = true; BOOL ok = GetOpenFileNameW(&ofn); g.modal = false; if (!ok || !IsWindow(g.wnd)) return;
    std::vector<std::wstring> files; const wchar_t *p = buf.data(); std::wstring first = p; p += first.size() + 1;
    if (!*p) { if (fileExists(first)) files.push_back(first); }
    else for (; *p; p += wcslen(p) + 1) if (std::wstring full = joinPath(first, p); fileExists(full)) files.push_back(std::move(full));
    if (!files.empty()) { showWindow(); startTranscribeFiles(files); }
}

void onDropFiles(HDROP drop) {
    std::vector<std::wstring> files;
    for (UINT i = 0, n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0); i < n; i++)
        if (UINT len = DragQueryFileW(drop, i, nullptr, 0)) { std::wstring p(len, L'\0'); DragQueryFileW(drop, i, p.data(), len + 1); if (fileExists(p)) files.push_back(std::move(p)); }
    DragFinish(drop);
    if (!files.empty()) { showWindow(); startTranscribeFiles(files); } else setFormStatus(L"폴더가 아니라 오디오·비디오 파일을 끌어다 놓아 주세요.", true);
}

// ---- run-folder scanning, notifications & polling ---------------------------------------------

bool startedAfter(DWORD pid, ULONGLONG startedMs) {
    if (!startedMs) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid); if (!h) return false;
    FILETIME cr, ex, kn, us; bool ok = GetProcessTimes(h, &cr, &ex, &kn, &us) != FALSE; CloseHandle(h);
    return ok && fileTimeEpochMs(cr) > startedMs + 60000;
}

bool readActivity(const std::wstring &file, const std::wstring &key, Activity &a) {
    bool ok = false; Json j; if (!parseJson(readFile(file, &ok), j) || !ok || j.type != Json::Object) return false;
    a.key = key; a.recording = key.rfind(L"recording-", 0) == 0; a.pid = (DWORD)j.number(L"pid"); a.title = j.text(L"title"); a.startedMs = parseIsoMs(j.text(L"startedAt"));
    if (a.recording) {
        a.phase = j.text(L"phase", L"recording");
        if (const Json *au = j.get(L"audio")) {
            a.micMuted = au->flag(L"microphoneMuted"); a.micSilent = au->flag(L"microphoneSilent"); a.appExited = au->flag(L"appExited");
            if (const Json *ap = au->get(L"app"); ap && ap->type == Json::Object) a.appName = ap->text(L"name");
        }
        a.stopRequested = fileExists(joinPath(g.paths.runDir, key + L".stop")); a.pauseRequested = fileExists(joinPath(g.paths.runDir, key + L".pause"));
        a.paused = j.flag(L"paused"); a.pausedAtMs = parseIsoMs(j.text(L"pausedAt")); a.pausedMs = j.number(L"pausedMs"); a.lastText = j.text(L"lastText");
    } else {
        a.phase = j.text(L"phase", L"transcribing"); a.totalSeconds = j.has(L"totalSeconds") ? j.number(L"totalSeconds") : -1;
        a.doneSeconds = j.number(L"doneSeconds"); a.index = (int)j.number(L"index"); a.count = std::max(1, (int)j.number(L"count", 1));
    }
    return a.pid != 0;
}

std::vector<Finished> scanRunDir() {
    std::vector<Activity> found; std::vector<Finished> finished; WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(joinPath(g.paths.runDir, L"*.json").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        ULONGLONG now = nowEpochMs();
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring name = fd.cFileName; if (name.size() < 6 || name.compare(name.size() - 5, 5, L".json") != 0) continue;
            std::wstring key = name.substr(0, name.size() - 5), file = joinPath(g.paths.runDir, name);
            if (key.rfind(L"recording-", 0) == 0 || key.rfind(L"transcribe-", 0) == 0) {
                Activity a; if (!readActivity(file, key, a)) continue;
                if (!processAlive(a.pid) || startedAfter(a.pid, a.startedMs)) {
                    if (!g.probe) { DeleteFileW(file.c_str()); DeleteFileW(joinPath(g.paths.runDir, key + L".stop").c_str()); DeleteFileW(joinPath(g.paths.runDir, key + L".pause").c_str()); }
                    continue;
                }
                found.push_back(std::move(a));
            } else if (key.rfind(L"finished-", 0) == 0 && !g.probe) {
                bool ok = false, stale = g.firstPoll && now - fileTimeEpochMs(fd.ftLastWriteTime) > kStaleNoticeMs; Json j;
                if (parseJson(readFile(file, &ok), j) && ok && !stale && j.type == Json::Object)
                    finished.push_back({j.text(L"kind") == L"recording", j.flag(L"ok"), j.text(L"title"), j.text(L"error"), j.text(L"textPath")});
                if (ok) DeleteFileW(file.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(found.begin(), found.end(), [](const Activity &a, const Activity &b) { return a.startedMs != b.startedMs ? a.startedMs < b.startedMs : a.key < b.key; });
    g.activities = std::move(found); g.firstPoll = false; return finished;
}

void announce(const std::vector<Finished> &finished) {
    if (finished.empty()) return;
    int failed = (int)std::count_if(finished.begin(), finished.end(), [](const Finished &x) { return !x.ok; });
    std::wstring multiHead = std::to_wstring(finished.size()) + L"개 작업이 끝났어요" + (failed ? L" · 실패 " + std::to_wstring(failed) + L"개" : L"");
    if (form.status && !form.starting && !form.transcribing) {
        std::wstring s = finished.size() == 1
            ? L"'" + finished[0].title + L"' " + (finished[0].recording ? L"녹음" : L"파일 전사") + (finished[0].ok ? L" 완료" : L" 실패") + (!finished[0].ok && !finished[0].error.empty() ? L": " + finished[0].error : L"")
            : multiHead;
        setFormStatus(s, failed > 0); if (!failed) SetTimer(g.wnd, TIMER_CLEAR_STATUS, 8000, nullptr);
    }
    if (finished.size() == 1) {
        const auto &f = finished[0]; std::wstring what = f.recording ? L"녹음" : L"파일 전사";
        if (f.ok && !f.textPath.empty()) { g.lastNoticePath = f.textPath; notify(what + L" 완료", f.title + L" — 전사본을 " + fileName(f.textPath) + L"(으)로 저장했어요 (클릭해 열기)"); }
        else if (f.ok) { g.lastNoticePath = g.paths.outputDir; notify(what + L" 완료", f.title + L" — 노트에 저장했어요"); }
        else { g.lastNoticePath.clear(); notify(what + L" 실패", f.title + (f.error.empty() ? L"" : L": " + f.error), true); }
        return;
    }
    g.lastNoticePath = failed < (int)finished.size() ? g.paths.outputDir : L"";
    std::wstring text; for (const auto &f : finished) text += (text.empty() ? L"" : L", ") + f.title + (f.ok ? L"" : L" (실패)");
    notify(multiHead, text, failed > 0);
}

void poll() {
    if (!IsWindow(g.wnd)) return;
    announce(scanRunDir());
    std::set<std::wstring> stillBad;
    auto warnOnce = [&](const std::wstring &k, const std::wstring &t, const std::wstring &b) { stillBad.insert(k); if (!g.warned.count(k)) { g.lastNoticePath.clear(); notify(t, b, true); } };
    for (const Activity &a : g.activities) {
        if (!a.live()) continue;
        if (a.micMuted || a.micSilent) warnOnce(a.key, a.micMuted ? L"마이크가 음소거돼 있어요" : L"마이크 신호가 없어요", a.title + L" — 마이크 소리가 녹음되지 않고 있어요. 음소거 키나 Windows 소리 설정을 확인하세요.");
        if (a.appExited) warnOnce(a.key + L"#app", a.appName + L"이(가) 종료됐어요", a.title + L" — 이제 그 프로그램 소리는 녹음되지 않아요. 다시 열었다면 새 녹음을 시작하세요.");
    }
    g.warned = std::move(stillBad);
    int rec = liveRecordings(), other = (int)g.activities.size() - rec;
    std::wstring tip = L"Scriptorium" + (rec ? L" · 녹음 중 " + std::to_wstring(rec) + L"개" : L"") + (other ? L" · 전사 중 " + std::to_wstring(other) + L"개" : L"") + (g.activities.size() == 1 ? L"\n" + g.activities[0].title : L"");
    setTray(rec ? TrayState::Recording : busy() ? TrayState::Working : TrayState::Idle, tip);
    refreshRows();
    bool inUse = form.starting || form.transcribing || form.cleaning || g.modal || IsWindowVisible(g.wnd);
    UINT wantPoll = (busy() || inUse) ? 1000 : 3000;
    if (!g.probe && wantPoll != g.pollIntervalMs) { g.pollIntervalMs = wantPoll; SetTimer(g.wnd, TIMER_POLL, wantPoll, nullptr); }
    if ((g.resident && !g.exitWhenIdle) || g.probe || busy() || inUse) g.idleSince = 0;
    else if (!g.idleSince) g.idleSince = GetTickCount64();
    else if (GetTickCount64() - g.idleSince >= kIdleExitMs) DestroyWindow(g.wnd);
}

// ---- actions, clean UI, autostart, menus ------------------------------------------------------

void stopRecording(const std::wstring &k) { touchFile(joinPath(g.paths.runDir, k + L".stop")); }
void setRecordingPaused(const std::wstring &k, bool p) { std::wstring f = joinPath(g.paths.runDir, k + L".pause"); if (p) touchFile(f); else DeleteFileW(f.c_str()); }
void stopAllRecordings() { for (const Activity &a : g.activities) if (a.live()) stopRecording(a.key); }

void requestExit() {
    if (form.starting) { modalBox(L"녹음을 시작하는 중이에요. 시작된 뒤에 다시 종료해 주세요.", MB_OK | MB_ICONINFORMATION, L"Scriptorium 종료"); return; }
    if (!busy()) { DestroyWindow(g.wnd); return; }
    int live = liveRecordings(), finishing = 0, files = 0;
    for (const Activity &a : g.activities) { if (a.recording && !a.live()) finishing++; else if (!a.recording) files++; }
    std::wstring waits = (live || finishing) ? L"녹음 전사" : L"";
    if (files) waits += (waits.empty() ? L"" : L"와 ") + std::wstring(L"파일 전사 ") + std::to_wstring(files) + L"개";
    if (modalBox((live ? L"녹음 " + std::to_wstring(live) + L"개를 정지하고, " : L"") + waits + L"가 모두 끝나면 Scriptorium을 종료할까요?\n\n그때까지는 트레이 아이콘이 남아 있어요.", MB_OKCANCEL | MB_ICONQUESTION, L"Scriptorium 종료") != IDOK || !IsWindow(g.wnd)) return;
    stopAllRecordings(); g.exitWhenIdle = true; ShowWindow(g.wnd, SW_HIDE); poll();
}

std::wstring sizeText(double b) { wchar_t buf[32]; swprintf_s(buf, b >= 1e9 ? L"%.1f GB" : b >= 1e6 ? L"%.1f MB" : L"%.0f KB", b >= 1e9 ? b / 1e9 : b >= 1e6 ? b / 1e6 : std::ceil(b / 1e3)); return buf; }

CleanPart cleanPart(const Json &j, const wchar_t *name) {
    const Json *o = j.get(name); if (!o || o->type != Json::Object) return {};
    auto len = [o](const wchar_t *k) { const Json *a = o->get(k); return a && a->type == Json::Array ? (int)a->arr.size() : 0; };
    return {(int)o->number(L"count"), len(L"inUse"), len(L"failed"), o->number(L"bytes")};
}

void runClean(const std::wstring &target, bool preview) {
    auto args = cliArgs({L"clean", target}); if (preview) args.push_back(L"--dry-run");
    runAsync<CleanResult>(WM_CLEAN_DONE, [args, target, preview](CleanResult &res) {
        res.target = target; res.preview = preview; RunResult r = runAndCapture(args, 120000); Json j;
        if (r.started && parseJson(r.out, j) && j.type == Json::Object) { res.ok = true; res.recordings = cleanPart(j, L"recordings"); res.run = cleanPart(j, L"run"); }
        else res.message = r.started ? cliError(r, L"정리하지 못했어요") : L"node.exe를 실행하지 못했어요";
    });
}

void startClean(const std::wstring &target) {
    if (form.cleaning) return;
    if (!cliReady()) { modalBox(L"Scriptorium 명령줄 도구를 찾지 못했어요.", MB_OK | MB_ICONWARNING, L"Scriptorium 정리"); return; }
    form.cleaning = true; updateFormEnabled(); runClean(target, true);
}

void onCleanDone(std::unique_ptr<CleanResult> res) {
    const wchar_t *cap = L"Scriptorium 정리";
    std::wstring kept = res->inUse() ? L"\n작업 중인 항목 " + std::to_wstring(res->inUse()) + L"개는 그대로 " : L"";
    if (!res->ok) modalBox(res->message, MB_OK | MB_ICONWARNING, cap);
    else if (res->preview && !res->count()) modalBox(L"지울 항목이 없어요." + (kept.empty() ? L"" : L"\n" + kept + L"둬요."), MB_OK | MB_ICONINFORMATION, cap);
    else if (res->preview) {
        std::wstring text = L"다음 항목을 지울까요? 지우면 되돌릴 수 없어요.\n";
        if (res->recordings.count) text += L"\n• 이전 녹음 음성 (recordings): " + std::to_wstring(res->recordings.count) + L"개, " + sizeText(res->recordings.bytes);
        if (res->run.count) text += L"\n• 작업 기록 (run): " + std::to_wstring(res->run.count) + L"개, " + sizeText(res->run.bytes);
        text += L"\n" + (kept.empty() ? L"" : kept + L"둬요.") + L"\n노트와 전사 내용은 지우지 않아요.";
        bool yes = modalBox(text, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2, cap) == IDOK;
        if (!IsWindow(g.wnd)) return; if (yes) { runClean(res->target, false); return; }
    } else {
        modalBox(std::to_wstring(res->count()) + L"개, " + sizeText(res->recordings.bytes + res->run.bytes) + L"를 지웠어요." +
                 (res->failed() ? L"\n" + std::to_wstring(res->failed()) + L"개는 지우지 못했어요." : L"") + (kept.empty() ? L"" : kept + L"뒀어요."),
                 MB_OK | (res->failed() ? MB_ICONWARNING : MB_ICONINFORMATION), cap);
    }
    if (IsWindow(g.wnd)) { form.cleaning = false; updateFormEnabled(); }
}

bool autostartEnabled() { std::wstring v = lowerText(regStr(kRunKey, L"Scriptorium", RRF_RT_REG_SZ)); return !v.empty() && v.find(lowerText(exePath())) != std::wstring::npos; }
void setAutostart(bool on) {
    HKEY key; if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return;
    if (on) { std::wstring cmd = quoteArg(exePath()) + L" --tray" + (g.dataDirArg.empty() ? L"" : L" --data-dir " + quoteArg(g.paths.dataDir)); RegSetValueExW(key, L"Scriptorium", 0, REG_SZ, reinterpret_cast<const BYTE *>(cmd.c_str()), (DWORD)((cmd.size() + 1) * sizeof(wchar_t))); }
    else RegDeleteValueW(key, L"Scriptorium");
    RegCloseKey(key);
}

void appendCleanItems(HMENU m) {
    UINT fl = MF_STRING | (form.cleaning ? MF_GRAYED : MF_ENABLED);
    for (auto [id, lbl] : std::initializer_list<std::pair<UINT, const wchar_t *>>{
             {ID_CLEAN_RECORDINGS, L"이전 녹음 음성 비우기 (recordings)…"}, {ID_CLEAN_RUN, L"작업 기록 비우기 (run)…"}, {ID_CLEAN_ALL, L"모두 비우기…"}})
        AppendMenuW(m, fl, id, lbl);
}

void showMenu(POINT pt) {
    HMENU m = CreatePopupMenu(), cm = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, ID_SHOW, L"열기");
    AppendMenuW(m, MF_STRING | (form.transcribing ? MF_GRAYED : MF_ENABLED), ID_TRANSCRIBE, L"파일 전사…");
    g.menuStopKeys.clear();
    for (const Activity &a : g.activities) {
        if (!a.live() || a.stopRequested) continue;
        if (g.menuStopKeys.empty()) AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        std::wstring lbl = L"정지: " + a.title + L" (" + clockText(a.recordedSeconds(), true) + (a.paused ? L", 일시 정지됨)" : L")");
        for (size_t i = 0; (i = lbl.find(L'&', i)) != std::wstring::npos; i += 2) lbl.insert(i, 1, L'&');
        AppendMenuW(m, MF_STRING, ID_STOP_FIRST + (UINT)g.menuStopKeys.size(), lbl.c_str()); g.menuStopKeys.push_back(a.key);
    }
    if (g.menuStopKeys.size() > 1) AppendMenuW(m, MF_STRING, ID_STOP_ALL, L"녹음 모두 정지");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_OPEN_OUTPUT, L"녹음 폴더 열기"); AppendMenuW(m, MF_STRING, ID_OPEN_DATA, L"데이터 폴더 열기");
    appendCleanItems(cm); AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(cm), L"정리");
    AppendMenuW(m, MF_STRING | (autostartEnabled() ? MF_CHECKED : MF_UNCHECKED), ID_AUTOSTART, L"Windows 시작 시 실행");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr); AppendMenuW(m, MF_STRING, ID_EXIT, L"종료");
    SetMenuDefaultItem(m, ID_SHOW, FALSE); SetForegroundWindow(g.wnd);
    TrackPopupMenuEx(m, (GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN) | TPM_BOTTOMALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, g.wnd, nullptr);
    PostMessageW(g.wnd, WM_NULL, 0, 0); DestroyMenu(m);
}

void onCommand(UINT id, UINT code) {
    if (id >= ID_STOP_FIRST && id < ID_STOP_FIRST + g.menuStopKeys.size()) { stopRecording(g.menuStopKeys[id - ID_STOP_FIRST]); poll(); return; }
    size_t row = 0; int part = rowPart(id, &row);
    if (part == ROW_STOP || part == ROW_PAUSE) {
        if (row < g.activities.size() && g.activities[row].live()) { if (part == ROW_STOP) stopRecording(g.activities[row].key); else setRecordingPaused(g.activities[row].key, !g.activities[row].pauseRequested); }
        poll(); return;
    }
    switch (id) {
    case IDCANCEL: ShowWindow(g.wnd, SW_HIDE); break;
    case IDOK: case ID_START: if (code == BN_CLICKED) startRecording(); break;
    case ID_TRANSCRIBE: if (code == BN_CLICKED) pickTranscribeFiles(); break;
    case ID_SOURCE: if (code == CBN_SELCHANGE) updateFormEnabled(); break;
    case ID_OUTPUT_DEVICE: if (code == CBN_SELCHANGE) updateAppsForSelectedSpeaker(false); break;
    case ID_APP_REFRESH: if (code == BN_CLICKED) requestLists(); break;
    case ID_ADVANCED: case ID_DIARIZE: if (code == BN_CLICKED) fitWindow(); break;
    case ID_SHOW: showWindow(); break;
    case ID_OPEN_DATA: openFolder(g.paths.dataDir); break;
    case ID_OPEN_OUTPUT: openFolder(g.paths.outputDir); break;
    case ID_CLEAN: if (code == BN_CLICKED) { RECT rc; GetWindowRect(form.clean, &rc); HMENU m = CreatePopupMenu(); appendCleanItems(m); TrackPopupMenuEx(m, TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_LEFTBUTTON, rc.left, rc.top, g.wnd, nullptr); DestroyMenu(m); } break;
    case ID_CLEAN_RECORDINGS: startClean(L"recordings"); break;
    case ID_CLEAN_RUN: startClean(L"run"); break;
    case ID_CLEAN_ALL: startClean(L"all"); break;
    case ID_AUTOSTART: setAutostart(!autostartEnabled()); break;
    case ID_STOP_ALL: stopAllRecordings(); poll(); break;
    case ID_EXIT: requestExit(); break;
    }
}

// ---- app.json, probe, WndProc, --quit, entry point --------------------------------------------

std::wstring appFilePath() { return joinPath(g.paths.runDir, L"app.json"); }

void writeProbe() {
    const Paths &p = g.paths; std::string acts = "[";
    for (size_t i = 0; i < g.activities.size(); i++) {
        const Activity &a = g.activities[i]; bool warn = false;
        acts += (i ? "," : "") + JObj().str("key", a.key).str("title", a.title).str("phase", a.phase).str("status", statusText(a, &warn)).flag("paused", a.paused).str("lastText", a.lastText).done();
    }
    writeFileAtomic(g.probeFile,
        JObj().flag("ok", true).num("pid", GetCurrentProcessId()).flag("tray", g.trayAdded).num("dpi", windowDpi()).str("exe", exePath())
              .flag("packaged", p.packaged).str("root", p.root).str("node", p.node).flag("nodeFound", fileExists(p.node)).str("cli", p.cli).flag("cliFound", fileExists(p.cli))
              .str("dataDir", p.dataDir).str("outputDir", p.outputDir).flag("darkMode", g.darkMode).flag("dropAccept", (GetWindowLongPtrW(g.wnd, GWL_EXSTYLE) & WS_EX_ACCEPTFILES) != 0)
              .flag("hasOutputDevice", form.output != nullptr).raw("activities", acts + "]").done() + "\n");
}

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g.taskbarCreated && msg == g.taskbarCreated) { g.trayAdded = false; g.trayIconDpi = 0; addTrayIcon(); return 0; }
    if (g.quitMessage && msg == g.quitMessage) return (DestroyWindow(hwnd), 0);
    if (g.showMessage && msg == g.showMessage) { if (wp == 1) g.resident = true, g.exitWhenIdle = false; showWindow(); return 0; }
    switch (msg) {
    case WM_TRAY:
        if (LOWORD(lp) == WM_LBUTTONUP || LOWORD(lp) == NIN_SELECT || LOWORD(lp) == NIN_KEYSELECT) showWindow();
        else if (LOWORD(lp) == NIN_BALLOONUSERCLICK) {
            if (!g.lastNoticePath.empty() && (fileExists(g.lastNoticePath) || dirExists(g.lastNoticePath))) ShellExecuteW(g.wnd, L"open", g.lastNoticePath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            else showWindow();
        } else if (LOWORD(lp) == WM_CONTEXTMENU) showMenu({GET_X_LPARAM(wp), GET_Y_LPARAM(wp)});
        return 0;
    case WM_DROPFILES: onDropFiles(reinterpret_cast<HDROP>(wp)); return 0;
    case WM_VSCROLL: {
        SCROLLINFO si{sizeof si, SIF_ALL}; GetScrollInfo(hwnd, SB_VERT, &si);
        int code = LOWORD(wp), page = std::max(S(24), g.viewH - S(24));
        scrollTo(code == SB_LINEUP ? g.scrollY - S(24) : code == SB_LINEDOWN ? g.scrollY + S(24) : code == SB_PAGEUP ? g.scrollY - page :
                 code == SB_PAGEDOWN ? g.scrollY + page : (code == SB_THUMBTRACK || code == SB_THUMBPOSITION) ? si.nTrackPos : code == SB_TOP ? 0 : code == SB_BOTTOM ? g.contentH : g.scrollY);
        return 0;
    }
    case WM_MOUSEWHEEL: if (g.contentH > g.viewH) scrollTo(g.scrollY - MulDiv(GET_WHEEL_DELTA_WPARAM(wp), S(48), WHEEL_DELTA)); return 0;
    case WM_SETTINGCHANGE: if (lp && _wcsicmp(reinterpret_cast<const wchar_t *>(lp), L"ImmersiveColorSet") == 0) applyTheme(); return 0;
    case WM_COMMAND: onCommand(LOWORD(wp), HIWORD(wp)); return 0;
    case WM_TIMER:
        if (wp == TIMER_PROBE) { KillTimer(hwnd, TIMER_PROBE); writeProbe(); DestroyWindow(hwnd); }
        else if (wp == TIMER_POLL) poll();
        else if (wp == TIMER_CLEAR_STATUS) { KillTimer(hwnd, TIMER_CLEAR_STATUS); if (!form.starting && !form.transcribing && !form.statusError) setFormStatus(L"", false); }
        return 0;
    case WM_CTLCOLORSTATIC: case WM_CTLCOLORBTN: {
        HDC dc = reinterpret_cast<HDC>(wp); UINT id = (UINT)GetDlgCtrlID(reinterpret_cast<HWND>(lp));
        COLORREF fg = g.darkMode ? kDarkText : GetSysColor(COLOR_WINDOWTEXT), muted = g.darkMode ? kDarkMuted : GetSysColor(COLOR_GRAYTEXT), warnC = g.darkMode ? kDarkWarn : kLightWarn, c = fg;
        SetBkColor(dc, g.darkMode ? kDarkBg : GetSysColor(COLOR_WINDOW));
        size_t row = 0; int part = rowPart(id, &row);
        if (id == ID_EMPTY || part == ROW_TEXT) c = muted; else if (id == ID_FORM_STATUS) c = form.statusError ? warnC : muted; else if (part == ROW_STATUS) c = g.rows[row].warn ? warnC : muted;
        SetTextColor(dc, c); return reinterpret_cast<LRESULT>(g.darkMode && g.darkBgBrush ? g.darkBgBrush : GetSysColorBrush(COLOR_WINDOW));
    }
    case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX:
        if (!g.darkMode) break;
        SetBkColor(reinterpret_cast<HDC>(wp), kDarkEditBg); SetTextColor(reinterpret_cast<HDC>(wp), kDarkText);
        return reinterpret_cast<LRESULT>(g.darkEditBrush ? g.darkEditBrush : GetSysColorBrush(COLOR_WINDOW));
    case WM_DPICHANGED: {
        const RECT *r = reinterpret_cast<const RECT *>(lp);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        g.trayIconDpi = 0; setTray(g.trayState, g.tip); ensureFonts();
        for (HWND c = GetWindow(hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
            UINT id = (UINT)GetDlgCtrlID(c); size_t row = 0;
            SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>((id == ID_RUNNING_HEADER || id == ID_NEW_HEADER || rowPart(id, &row) == ROW_TITLE) ? g.boldFont : g.font), TRUE);
        }
        fitWindow(); return 0;
    }
    case WM_ACTIVATE: if (LOWORD(wp) == WA_INACTIVE) { if (HWND f = GetFocus(); f && IsChild(hwnd, f)) g.lastFocus = f; } else restoreFocus(); return 0;
    case WM_LISTS_LOADED: applyLists(std::unique_ptr<Lists>(reinterpret_cast<Lists *>(lp))); return 0;
    case WM_LAUNCH_DONE: onLaunchDone(std::unique_ptr<LaunchResult>(reinterpret_cast<LaunchResult *>(lp))); return 0;
    case WM_CLEAN_DONE: onCleanDone(std::unique_ptr<CleanResult>(reinterpret_cast<CleanResult *>(lp))); return 0;
    case WM_CLOSE: ShowWindow(hwnd, SW_HIDE); return 0;
    case WM_ERASEBKGND: { RECT rc; GetClientRect(hwnd, &rc); FillRect(reinterpret_cast<HDC>(wp), &rc, g.darkMode && g.darkBgBrush ? g.darkBgBrush : GetSysColorBrush(COLOR_WINDOW)); return 1; }
    case WM_DESTROY: {
        NOTIFYICONDATAW nid = makeNid(0); Shell_NotifyIconW(NIM_DELETE, &nid); g.trayAdded = false;
        if (g.darkBgBrush) DeleteObject(g.darkBgBrush), g.darkBgBrush = nullptr; if (g.darkEditBrush) DeleteObject(g.darkEditBrush), g.darkEditBrush = nullptr;
        PostQuitMessage(0); return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int quitRunningCopies() {
    struct Ctx { UINT quit; std::wstring self; std::vector<HANDLE> procs; } ctx{RegisterWindowMessageW(kQuitMsg), exePath(), {}};
    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        auto *c = reinterpret_cast<Ctx *>(lp); wchar_t cls[64], img[MAX_PATH * 4]; DWORD pid = 0, n = (DWORD)std::size(img);
        if (!GetClassNameW(w, cls, 64) || wcsncmp(cls, kClassPrefix, wcslen(kClassPrefix)) != 0) return TRUE;
        GetWindowThreadProcessId(w, &pid); if (pid == GetCurrentProcessId()) return TRUE;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
        if (h && QueryFullProcessImageNameW(h, 0, img, &n) && _wcsicmp(longPath(img).c_str(), c->self.c_str()) == 0) { PostMessageW(w, c->quit, 0, 0); c->procs.push_back(h); }
        else if (h) CloseHandle(h);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    bool allGone = true; for (HANDLE h : ctx.procs) { allGone &= WaitForSingleObject(h, 10000) == WAIT_OBJECT_0; CloseHandle(h); }
    return allGone ? 0 : 1;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    g.inst = inst; bool background = false, trayOnly = false; int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--probe" && i + 1 < argc) g.probeFile = argv[++i]; else if (a == L"--data-dir" && i + 1 < argc) g.dataDirArg = argv[++i];
        else if (a == L"--background") background = true; else if (a == L"--tray") trayOnly = true;
        else if (a == L"--quit") { LocalFree(argv); return quitRunningCopies(); }
    }
    LocalFree(argv);
    g.probe = !g.probeFile.empty(); g.resident = !background && !g.probe;
    SetCurrentProcessExplicitAppUserModelID(L"Scriptorium.App"); g.paths = resolvePaths(g.dataDirArg);
    g.showMessage = RegisterWindowMessageW(kShowMsg); g.quitMessage = RegisterWindowMessageW(kQuitMsg);
    const std::wstring suffix = instanceSuffix(g.paths.dataDir), windowClass = kClassPrefix + suffix;
    HANDLE mutex = g.probe ? nullptr : CreateMutexW(nullptr, TRUE, (kMutexPrefix + suffix).c_str());
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (!background) if (HWND other = FindWindowW(windowClass.c_str(), nullptr)) { DWORD pid = 0; GetWindowThreadProcessId(other, &pid); AllowSetForegroundWindow(pid); PostMessageW(other, g.showMessage, 1, 0); }
        return (CloseHandle(mutex), 0);
    }

    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES}; InitCommonControlsEx(&icc);
    if (auto setMode = dynProc<int(WINAPI *)(int)>(L"uxtheme.dll", MAKEINTRESOURCEA(135))) setMode(1);
    if (auto flush = dynProc<void(WINAPI *)()>(L"uxtheme.dll", MAKEINTRESOURCEA(136))) flush();
    auto loadIco = [&](int sm) { return static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(sm), GetSystemMetrics(sm), LR_DEFAULTCOLOR)); };
    WNDCLASSEXW wc{sizeof wc}; wc.lpfnWndProc = wndProc; wc.hInstance = inst; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = loadIco(SM_CXICON); wc.hIconSm = loadIco(SM_CXSMICON); wc.lpszClassName = g.probe ? kProbeClass : windowClass.c_str();
    RegisterClassExW(&wc);

    g.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g.wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_CONTROLPARENT, wc.lpszClassName, L"Scriptorium", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN,
                            CW_USEDEFAULT, CW_USEDEFAULT, kClientWidth, 300, nullptr, nullptr, inst, nullptr);
    if (!g.wnd) return 1;
    DragAcceptFiles(g.wnd, TRUE);
    for (UINT m : {g.taskbarCreated, g.showMessage, g.quitMessage, (UINT)WM_DROPFILES, 0x0049u}) ChangeWindowMessageFilterEx(g.wnd, m, MSGFLT_ALLOW, nullptr);

    addTrayIcon();
    if (!g.probe) { makeDirs(g.paths.runDir); writeFileAtomic(appFilePath(), JObj().num("pid", GetCurrentProcessId()).done() + "\n"); }
    loadSettings(); applyTheme(); createForm(); applyTheme(); poll();
    if (!g.probe) requestLists();
    if (g.probe) { SetTimer(g.wnd, TIMER_POLL, 1000, nullptr); SetTimer(g.wnd, TIMER_PROBE, 3000, nullptr); }
    else if (g.resident && !trayOnly) showWindow();

    for (MSG m; GetMessageW(&m, nullptr, 0, 0) > 0;) if (!IsDialogMessageW(g.wnd, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
    for (HICON i : g.trayIcons) if (i) DestroyIcon(i);
    if (!g.probe) { Json j; if (parseJson(readFile(appFilePath()), j) && (DWORD)j.number(L"pid") == GetCurrentProcessId()) DeleteFileW(appFilePath().c_str()); }
    if (mutex) CloseHandle(mutex);
    return 0;
}
