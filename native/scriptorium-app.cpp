// Scriptorium.exe - the tray app. A small Win32 program that lives in the notification area while
// Scriptorium is working: it shows what is recording or transcribing, starts new recordings and
// stops running ones. It does no audio work itself; it runs the CLI (`scriptorium record --detach`)
// and watches the state files the CLI keeps in <data>\run (see src/activity.js), so recordings
// started from the CLI or from Claude (MCP) show up here too, and closing the app never stops one.
//
//   Scriptorium.exe [--data-dir <dir>]     open the app: tray icon + window; stays until "종료".
//                                          A second launch brings the running app forward.
//   Scriptorium.exe --background [...]     tray icon only; exits by itself once nothing is running.
//                                          Does nothing if the app is already running.
//   Scriptorium.exe --tray [...]           tray icon only, but stays until "종료" (Windows start-up)
//   Scriptorium.exe --quit                 closes every running copy of this exe (installer, uninstaller);
//                                          recordings are separate processes and are not touched
//   Scriptorium.exe --probe <file> [...]   write a JSON self-check to <file> after 3 s and exit
//                                          (runs next to a real instance; for scripts and tests)

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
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

#include "app/json.h"
#include "app/util.h"

using namespace app;

namespace {

// One app per data folder: the names get a hash of the folder appended (see instanceSuffix).
constexpr wchar_t kMutexPrefix[] = L"Local\\Scriptorium.App.";
constexpr wchar_t kClassPrefix[] = L"Scriptorium.App.";
constexpr wchar_t kProbeClass[] = L"Scriptorium.App.Probe";
constexpr wchar_t kShowMessageName[] = L"Scriptorium.App.Show";
constexpr wchar_t kQuitMessageName[] = L"Scriptorium.App.Quit";
constexpr UINT kTrayId = 1;
constexpr UINT WM_TRAY = WM_APP + 1;

enum MenuId : UINT {
    ID_SHOW = 100,
    ID_OPEN_DATA,
    ID_OPEN_OUTPUT,
    ID_AUTOSTART,
    ID_CLEAN_RECORDINGS,
    ID_CLEAN_RUN,
    ID_CLEAN_ALL,
    ID_STOP_ALL,
    ID_EXIT,
    ID_STOP_FIRST = 1000,  // + index into the menu's snapshot of recordings
    ID_ROW_FIRST = 10000,  // window rows: + row * kRowIds + RowPart; above every other id
};
constexpr UINT kRowIds = 6;
constexpr UINT ID_EMPTY = 1900;
constexpr UINT ID_RUNNING_HEADER = 1901;
// the new-recording form
enum FormId : UINT {
    ID_NEW_HEADER = 3000,
    ID_LABEL,  // all field labels share it
    ID_TITLE,
    ID_SOURCE,
    ID_MIC,
    ID_OUTPUT_DEVICE,  // which playback device (speaker/headphone/virtual cable)
    ID_APP,            // which program's sound on the chosen output device (all of them, or one)
    ID_APP_REFRESH,    // reloads the device and program lists
    ID_LANG,
    ID_ADVANCED,
    ID_DIARIZE,
    ID_SPEAKERS,
    ID_DURATION,
    ID_PROMPT,
    ID_START,
    ID_TRANSCRIBE,  // opens file picker to transcribe audio/video files
    ID_CLEAN,  // the 정리 button: opens the same choices as the tray menu's 정리
    ID_FORM_STATUS,
};
constexpr int kClientWidth = 360;  // at 96 DPI

constexpr UINT WM_LISTS_LOADED = WM_APP + 2;     // lParam: Lists* from a worker thread
constexpr UINT WM_START_DONE = WM_APP + 3;       // lParam: StartResult* from a worker thread
constexpr UINT WM_CLEAN_DONE = WM_APP + 4;       // lParam: CleanResult* from a worker thread
constexpr UINT WM_TRANSCRIBE_DONE = WM_APP + 5;  // lParam: TranscribeResult* from a worker thread

enum TimerId : UINT_PTR { TIMER_PROBE = 1, TIMER_POLL, TIMER_CLEAR_STATUS };
constexpr ULONGLONG kIdleExitMs = 15000;           // background mode: linger so the last notice can be read
constexpr ULONGLONG kStaleNoticeMs = 10 * 60 * 1000;  // notices older than this at start-up are dropped

// ---- where things are ---------------------------------------------------------

struct Paths {
    std::wstring root;     // the Scriptorium folder (packaged) or the repository (development)
    std::wstring node;     // node.exe that runs the CLI
    std::wstring cli;      // bin\scriptorium.js
    std::wstring dataDir;  // notes, recordings, run\ (same rule as src/env.js)
    std::wstring runDir;
    std::wstring outputDir;  // recordings and their transcripts (same rule as src/output.js)
    bool packaged = false;
};

/**
 * The user's Documents folder as Explorer has it (it may have been moved, e.g. to OneDrive), read
 * from the same registry value src/output.js reads.
 */
std::wstring documentsDir() {
    wchar_t buf[MAX_PATH * 4];
    DWORD size = sizeof buf;
    // RRF_RT_REG_EXPAND_SZ values are expanded (%USERPROFILE%\...) by RegGetValueW
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders",
                     L"Personal", RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, buf, &size) == ERROR_SUCCESS &&
        buf[0])
        return buf;
    return joinPath(envVar(L"USERPROFILE"), L"Documents");
}

std::wstring findOnPath(const wchar_t *exe) {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = SearchPathW(nullptr, exe, nullptr, (DWORD)std::size(buf), buf, nullptr);
    return n && n < std::size(buf) ? std::wstring(buf, n) : std::wstring();
}

/**
 * Packaged:     <root>\Scriptorium.exe, <root>\runtime\node.exe, <root>\app\bin\scriptorium.js
 * Development:  <repo>\build\app\Scriptorium.exe, node on PATH, <repo>\bin\scriptorium.js
 */
/**
 * One app per data folder: a hash of the folder (case-insensitive, no trailing slash) for the
 * mutex and window class names, so `scriptorium app --data-dir X` gets its own app for X.
 */
std::wstring instanceSuffix(const std::wstring &dataDir) {
    std::wstring d = dataDir;
    while (d.size() > 3 && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
    CharLowerBuffW(d.data(), (DWORD)d.size());
    unsigned long long h = 1469598103934665603ULL;  // FNV-1a
    for (wchar_t c : d) {
        h ^= (unsigned long long)c;
        h *= 1099511628211ULL;
    }
    wchar_t buf[17];
    swprintf_s(buf, L"%016llx", h);
    return buf;
}

Paths resolvePaths(const std::wstring &dataDirArg) {
    Paths p;
    std::wstring exeDir = parentDir(exePath());
    if (fileExists(joinPath(exeDir, L"app\\bin\\scriptorium.js"))) {
        p.packaged = true;
        p.root = exeDir;
        p.cli = joinPath(exeDir, L"app\\bin\\scriptorium.js");
        p.node = joinPath(exeDir, L"runtime\\node.exe");
    } else {
        for (std::wstring d = exeDir; !d.empty(); d = parentDir(d)) {
            if (fileExists(joinPath(d, L"bin\\scriptorium.js")) && fileExists(joinPath(d, L"package.json"))) {
                p.root = d;
                p.cli = joinPath(d, L"bin\\scriptorium.js");
                break;
            }
        }
        std::wstring bundled = joinPath(p.root, L"runtime\\node.exe");
        p.node = fileExists(bundled) ? bundled : findOnPath(L"node.exe");
    }
    if (!dataDirArg.empty()) p.dataDir = fullPath(dataDirArg);
    else if (std::wstring home = envVar(L"SCRIPTORIUM_HOME"); !home.empty()) p.dataDir = fullPath(home);
    else p.dataDir = joinPath(envVar(L"USERPROFILE"), L".scriptorium");
    p.runDir = joinPath(p.dataDir, L"run");
    if (std::wstring out = envVar(L"SCRIPTORIUM_OUTPUT"); !out.empty()) p.outputDir = fullPath(out);
    else p.outputDir = joinPath(documentsDir(), L"Scriptorium");
    return p;
}

// ---- time ------------------------------------------------------------------------------

ULONGLONG nowEpochMs() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u{{ft.dwLowDateTime, ft.dwHighDateTime}};
    return (u.QuadPart - 116444736000000000ULL) / 10000;
}

/** "2026-11-18T09:26:10.347Z" (what JavaScript's toISOString writes) to epoch ms; 0 if unreadable. */
ULONGLONG parseIsoMs(const std::wstring &s) {
    SYSTEMTIME st{};
    int y, mo, d, h, mi, sec, ms = 0;
    if (swscanf_s(s.c_str(), L"%d-%d-%dT%d:%d:%d.%dZ", &y, &mo, &d, &h, &mi, &sec, &ms) < 6) return 0;
    st.wYear = (WORD)y, st.wMonth = (WORD)mo, st.wDay = (WORD)d;
    st.wHour = (WORD)h, st.wMinute = (WORD)mi, st.wSecond = (WORD)sec, st.wMilliseconds = (WORD)ms;
    FILETIME ft;
    if (!SystemTimeToFileTime(&st, &ft)) return 0;
    ULARGE_INTEGER u{{ft.dwLowDateTime, ft.dwHighDateTime}};
    return (u.QuadPart - 116444736000000000ULL) / 10000;
}

ULONGLONG fileTimeEpochMs(const FILETIME &ft) {
    ULARGE_INTEGER u{{ft.dwLowDateTime, ft.dwHighDateTime}};
    return u.QuadPart > 116444736000000000ULL ? (u.QuadPart - 116444736000000000ULL) / 10000 : 0;
}

/** 75 -> "1:15", 3725 -> "1:02:05"; with padMinutes 75 -> "01:15" (a recording's clock) */
std::wstring clockText(long long seconds, bool padMinutes = false) {
    if (seconds < 0) seconds = 0;
    wchar_t buf[32];
    if (seconds >= 3600)
        swprintf_s(buf, L"%lld:%02lld:%02lld", seconds / 3600, (seconds / 60) % 60, seconds % 60);
    else
        swprintf_s(buf, padMinutes ? L"%02lld:%02lld" : L"%lld:%02lld", seconds / 60, seconds % 60);
    return buf;
}

// ---- running work ---------------------------------------------------------------------

/** One recording or file transcription, read from its state file in <data>\run. */
struct Activity {
    std::wstring key;  // file name without .json: "recording-<id>" or "transcribe-<pid>"
    bool recording = false;
    DWORD pid = 0;
    std::wstring title;
    std::wstring phase;  // recording: "recording" | "finishing"; transcribe: "transcribing" | "finishing"
    ULONGLONG startedMs = 0;
    double totalSeconds = -1, doneSeconds = 0;  // transcribe
    int index = 0, count = 1;                   // transcribe: which file of how many
    bool micMuted = false, micSilent = false;   // recording
    std::wstring appName;                       // recording: the one program recorded, if not all
    bool appExited = false;                     // recording: ...and it was closed since
    bool stopRequested = false;                 // a .stop file is waiting for the recorder
    bool paused = false;                        // recording: paused (it follows its .pause file)
    ULONGLONG pausedAtMs = 0;                   // recording: when the current pause began
    double pausedMs = 0;                        // recording: earlier pauses, in total
    bool pauseRequested = false;                // a .pause file exists (the recorder follows within 250 ms)
    std::wstring lastText;                      // recording: the latest transcribed sentence

    /** Seconds recorded so far: paused time is not recorded, so it does not count. */
    long long recordedSeconds() const {
        if (!startedMs) return 0;
        ULONGLONG now = nowEpochMs();
        double off = pausedMs + (paused && pausedAtMs && now > pausedAtMs ? (double)(now - pausedAtMs) : 0.0);
        return std::max<long long>(0, (long long)(((double)(now - startedMs) - off) / 1000));
    }

    bool live() const { return recording && phase != L"finishing"; }
};

// ---- state ------------------------------------------------------------------------

enum class TrayState { Idle, Recording, Working };

struct Row {
    HWND title = nullptr, status = nullptr, stop = nullptr, pause = nullptr, text = nullptr;
    bool warn = false;
};

struct App {
    HINSTANCE inst = nullptr;
    HWND wnd = nullptr;
    Paths paths;
    bool resident = false;  // opened by the user: stays until "종료"
    bool exitWhenIdle = false;  // "종료" was chosen while work was running
    bool probe = false;
    std::wstring probeFile;
    UINT taskbarCreated = 0;
    UINT showMessage = 0;
    UINT quitMessage = 0;
    bool trayAdded = false;
    TrayState trayState = TrayState::Idle;
    std::wstring tip = L"Scriptorium";
    HICON trayIcons[3] = {};
    UINT trayIconDpi = 0;
    HFONT font = nullptr, boldFont = nullptr;
    UINT fontDpi = 0;
    ULONGLONG idleSince = 0;
    bool firstPoll = true;

    std::vector<Activity> activities;
    std::set<std::wstring> warned;  // recordings whose microphone problem was already announced
    std::vector<std::wstring> menuStopKeys;  // recordings listed in the open tray menu

    std::vector<Row> rows;
    std::wstring rowsShape = L"\x1";  // keys + stop-button visibility the rows were built for (none yet)
    HWND runningHeader = nullptr, emptyLabel = nullptr;
    HWND lastFocus = nullptr;  // focused control when the window was last deactivated
    std::wstring dataDirArg;   // --data-dir as given (empty: the default folder)
    bool modal = false;        // a message box or file dialog is open
    std::wstring lastNoticePath;  // .txt file or folder opened when clicking the latest completion toast
    bool darkMode = false;
    HBRUSH darkBgBrush = nullptr, darkEditBrush = nullptr;
    int scrollY = 0, contentH = 0, viewH = 0;
} g;

UINT windowDpi() { return g.wnd ? GetDpiForWindow(g.wnd) : 96; }
int scaled(int px, UINT dpi) { return MulDiv(px, (int)dpi, 96); }
int S(int px) { return scaled(px, windowDpi()); }

bool busy() { return !g.activities.empty(); }

enum RowPart { ROW_TITLE = 0, ROW_STATUS = 1, ROW_STOP = 2, ROW_PAUSE = 3, ROW_TEXT = 4 };

/** Which part of a window row a control id is (ROW_*), with the row; -1 for any other control. */
int rowPart(UINT id, size_t *row) {
    if (id < ID_ROW_FIRST) return -1;
    size_t r = (id - ID_ROW_FIRST) / kRowIds;
    if (r >= g.rows.size()) return -1;
    *row = r;
    return (int)((id - ID_ROW_FIRST) % kRowIds);
}

int liveRecordings() {
    return (int)std::count_if(g.activities.begin(), g.activities.end(), [](const Activity &a) { return a.live(); });
}

// ---- tray icon ------------------------------------------------------------------------

/**
 * The app icon at `size` px with a status dot in the lower right (none for idle). Drawn by hand
 * into a 32-bit bitmap so the dot's edge is anti-aliased and the icon keeps its transparency.
 */
HICON makeStateIcon(int size, TrayState state) {
    HICON base = static_cast<HICON>(LoadImageW(g.inst, MAKEINTRESOURCEW(1), IMAGE_ICON, size, size, LR_DEFAULTCOLOR));
    if (state == TrayState::Idle || !base) return base;

    ICONINFO ii{};
    if (!GetIconInfo(base, &ii)) return base;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = size;
    bi.bmiHeader.biHeight = -size;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    std::vector<uint32_t> px((size_t)size * size);
    HDC dc = GetDC(nullptr);
    bool ok = GetDIBits(dc, ii.hbmColor, 0, size, px.data(), &bi, DIB_RGB_COLORS) == size;
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (!ok) {
        ReleaseDC(nullptr, dc);
        return base;
    }

    // Recording: red. Working (transcribing, finishing a recording): blue.
    const bool rec = state == TrayState::Recording;
    const double fill[3] = {rec ? 229.0 : 37.0, rec ? 57.0 : 122.0, rec ? 53.0 : 245.0};  // r, g, b
    const double r = size * 0.24, ring = std::max(1.0, size / 16.0);
    const double cx = size - r - ring, cy = size - r - ring;
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            double d = std::hypot(x + 0.5 - cx, y + 0.5 - cy);
            double outer = std::clamp(r + ring - d + 0.5, 0.0, 1.0);  // dot + white ring coverage
            if (outer <= 0) continue;
            double inner = std::clamp(r - d + 0.5, 0.0, 1.0);  // dot coverage
            uint32_t &p = px[(size_t)y * size + x];
            double a0 = ((p >> 24) & 0xFF) / 255.0;
            // straight (non-premultiplied) colour of the existing pixel
            double b0 = a0 ? (p & 0xFF) / a0 : 0, g0 = a0 ? ((p >> 8) & 0xFF) / a0 : 0, r0 = a0 ? ((p >> 16) & 0xFF) / a0 : 0;
            // the ring is white; the dot is drawn on top of it
            double cr = 255 * (1 - inner) + fill[0] * inner, cg = 255 * (1 - inner) + fill[1] * inner,
                   cb = 255 * (1 - inner) + fill[2] * inner;
            double a = outer + a0 * (1 - outer);
            auto mix = [&](double top, double bottom) { return a ? (top * outer + bottom * a0 * (1 - outer)) / a : 0; };
            double nr = mix(cr, r0), ng = mix(cg, g0), nb = mix(cb, b0);
            // GDI icons take premultiplied alpha
            p = ((uint32_t)std::lround(a * 255) << 24) | ((uint32_t)std::lround(nr * a) << 16) |
                ((uint32_t)std::lround(ng * a) << 8) | (uint32_t)std::lround(nb * a);
        }
    }

    void *bits = nullptr;
    HBITMAP color = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (!color) return base;
    memcpy(bits, px.data(), px.size() * 4);
    HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
    ICONINFO out{TRUE, 0, 0, mask, color};
    HICON icon = CreateIconIndirect(&out);
    DeleteObject(color);
    DeleteObject(mask);
    if (!icon) return base;
    DestroyIcon(base);
    return icon;
}

void loadTrayIcons() {
    UINT dpi = windowDpi();
    if (dpi == g.trayIconDpi && g.trayIcons[0]) return;
    for (HICON &i : g.trayIcons)
        if (i) DestroyIcon(i), i = nullptr;
    int size = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    g.trayIcons[0] = makeStateIcon(size, TrayState::Idle);
    g.trayIcons[1] = makeStateIcon(size, TrayState::Recording);
    g.trayIcons[2] = makeStateIcon(size, TrayState::Working);
    g.trayIconDpi = dpi;
}

NOTIFYICONDATAW trayData(UINT flags) {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof nid;
    nid.hWnd = g.wnd;
    nid.uID = kTrayId;
    nid.uFlags = flags;
    return nid;
}

void fillTrayLook(NOTIFYICONDATAW &nid) {
    loadTrayIcons();
    nid.uFlags |= NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.hIcon = g.trayIcons[(int)g.trayState];
    wcsncpy_s(nid.szTip, g.tip.c_str(), _TRUNCATE);
}

bool addTrayIcon() {
    NOTIFYICONDATAW nid = trayData(NIF_MESSAGE);
    nid.uCallbackMessage = WM_TRAY;
    fillTrayLook(nid);
    g.trayAdded = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    if (g.trayAdded) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }
    return g.trayAdded;
}

/** Updates the icon and tooltip; re-adds the icon if Explorer lost it. */
void setTray(TrayState state, const std::wstring &tip) {
    if (state == g.trayState && tip == g.tip && g.trayAdded) return;
    g.trayState = state;
    g.tip = tip;
    NOTIFYICONDATAW nid = trayData(0);
    fillTrayLook(nid);
    if (Shell_NotifyIconW(NIM_MODIFY, &nid)) g.trayAdded = true;  // also when NIM_ADD timed out but worked
    else addTrayIcon();
}

void removeTrayIcon() {
    NOTIFYICONDATAW nid = trayData(0);
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g.trayAdded = false;
}

/** A Windows notification from the tray icon (shown as a toast on Windows 10/11). */
void notify(const std::wstring &title, const std::wstring &text, bool warning = false) {
    NOTIFYICONDATAW nid = trayData(NIF_INFO);
    wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(nid.szInfo, text.empty() ? L" " : text.c_str(), _TRUNCATE);
    nid.dwInfoFlags = (warning ? NIIF_WARNING : NIIF_INFO) | NIIF_RESPECT_QUIET_TIME;
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

// ---- theme (Windows 10/11 dark mode) ------------------------------------------------------

constexpr COLORREF kDarkBg = RGB(32, 32, 32);
constexpr COLORREF kDarkEditBg = RGB(45, 45, 45);
constexpr COLORREF kDarkText = RGB(240, 240, 240);
constexpr COLORREF kDarkMuted = RGB(170, 170, 170);
constexpr COLORREF kDarkWarn = RGB(255, 118, 108);
constexpr COLORREF kLightWarn = RGB(196, 43, 28);

bool isSystemDarkMode() {
    DWORD light = 1, size = sizeof light;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) == ERROR_SUCCESS)
        return light == 0;
    return false;
}

void setWindowThemeDyn(HWND hwnd, const wchar_t *subApp, const wchar_t *subId) {
    using Fn = HRESULT(WINAPI *)(HWND, LPCWSTR, LPCWSTR);
    static Fn fn = []() -> Fn {
        HMODULE m = LoadLibraryW(L"uxtheme.dll");
        return m ? reinterpret_cast<Fn>(GetProcAddress(m, "SetWindowTheme")) : nullptr;
    }();
    if (fn && hwnd) fn(hwnd, subApp, subId);
}

/** Lets Win32 popup menus and scrollbars follow the system dark mode on Windows 10 1903+ / 11. */
void enableDarkMenus() {
    HMODULE m = LoadLibraryW(L"uxtheme.dll");
    if (!m) return;
    using SetPreferredAppModeFn = int(WINAPI *)(int);
    using FlushMenuThemesFn = void(WINAPI *)();
    if (auto setMode = reinterpret_cast<SetPreferredAppModeFn>(GetProcAddress(m, MAKEINTRESOURCEA(135))))
        setMode(1);  // AllowDark
    if (auto flush = reinterpret_cast<FlushMenuThemesFn>(GetProcAddress(m, MAKEINTRESOURCEA(136)))) flush();
}

void applyControlTheme(HWND h) {
    if (!h) return;
    wchar_t cls[32]{};
    GetClassNameW(h, cls, (int)std::size(cls));
    if (_wcsicmp(cls, L"BUTTON") == 0) {
        DWORD type = (DWORD)GetWindowLongPtrW(h, GWL_STYLE) & BS_TYPEMASK;
        if (type == BS_AUTOCHECKBOX || type == BS_CHECKBOX) {
            // Classic rendering lets WM_CTLCOLORSTATIC paint light text on dark background.
            setWindowThemeDyn(h, g.darkMode ? L"" : nullptr, g.darkMode ? L"" : nullptr);
        } else {
            setWindowThemeDyn(h, g.darkMode ? L"DarkMode_Explorer" : nullptr, nullptr);
        }
    } else if (_wcsicmp(cls, L"COMBOBOX") == 0) {
        setWindowThemeDyn(h, g.darkMode ? L"DarkMode_CFD" : nullptr, nullptr);
    } else if (_wcsicmp(cls, L"EDIT") == 0) {
        setWindowThemeDyn(h, g.darkMode ? L"DarkMode_Explorer" : nullptr, nullptr);
    }
}

void applyTheme() {
    g.darkMode = isSystemDarkMode();
    if (g.darkMode) {
        if (!g.darkBgBrush) g.darkBgBrush = CreateSolidBrush(kDarkBg);
        if (!g.darkEditBrush) g.darkEditBrush = CreateSolidBrush(kDarkEditBg);
    }
    if (!g.wnd) return;
    using DwmSetAttrFn = HRESULT(WINAPI *)(HWND, DWORD, LPCVOID, DWORD);
    static DwmSetAttrFn dwmSetAttr = []() -> DwmSetAttrFn {
        HMODULE m = LoadLibraryW(L"dwmapi.dll");
        return m ? reinterpret_cast<DwmSetAttrFn>(GetProcAddress(m, "DwmSetWindowAttribute")) : nullptr;
    }();
    if (dwmSetAttr) {
        BOOL dark = g.darkMode ? TRUE : FALSE;
        // 20 = DWMWA_USE_IMMERSIVE_DARK_MODE (Win 10 20H1+ / Win 11); 19 = older Win 10 fallback
        if (FAILED(dwmSetAttr(g.wnd, 20, &dark, sizeof dark))) dwmSetAttr(g.wnd, 19, &dark, sizeof dark);
    }
    setWindowThemeDyn(g.wnd, g.darkMode ? L"DarkMode_Explorer" : nullptr, nullptr);
    for (HWND c = GetWindow(g.wnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) applyControlTheme(c);
    RedrawWindow(g.wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
}

// ---- window -------------------------------------------------------------------------------

void ensureFonts() {
    UINT dpi = windowDpi();
    if (g.font && g.fontDpi == dpi) return;
    if (g.font) DeleteObject(g.font);
    if (g.boldFont) DeleteObject(g.boldFont);
    NONCLIENTMETRICSW ncm{sizeof ncm};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, dpi);
    g.font = CreateFontIndirectW(&ncm.lfMessageFont);
    LOGFONTW bold = ncm.lfMessageFont;
    bold.lfWeight = FW_SEMIBOLD;
    g.boldFont = CreateFontIndirectW(&bold);
    g.fontDpi = dpi;
}

HWND makeChild(const wchar_t *cls, const wchar_t *text, DWORD style, UINT id, HFONT font) {
    HWND h = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, g.wnd,
                             reinterpret_cast<HMENU>(static_cast<UINT_PTR>(id)), g.inst, nullptr);
    SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
    applyControlTheme(h);
    return h;
}

void setTextIfChanged(HWND h, const std::wstring &text) {
    int n = GetWindowTextLengthW(h);
    std::wstring cur(n, L'\0');
    if (n) GetWindowTextW(h, cur.data(), n + 1);
    if (cur != text) SetWindowTextW(h, text.c_str());
}

std::wstring statusText(const Activity &a, bool *warn) {
    *warn = false;
    if (a.recording) {
        if (a.phase == L"finishing") return L"녹음 끝 · 전사 마무리 중…";
        std::wstring clock = clockText(a.recordedSeconds(), true);
        if (a.stopRequested) return L"녹음 " + clock + L" · 정지하는 중…";
        if (a.paused) return L"일시 정지됨 " + clock;
        std::wstring s = L"녹음 중 " + clock;
        if (a.micMuted) {
            *warn = true;
            return s + L" · 마이크가 음소거돼 있어요";
        }
        if (a.micSilent) {
            *warn = true;
            return s + L" · 마이크 신호가 없어요";
        }
        if (a.appExited) {
            *warn = true;
            return s + L" · " + a.appName + L" 종료됨";
        }
        if (!a.appName.empty()) return s + L" · " + a.appName;
        return s;
    }
    std::wstring s;
    if (a.phase == L"finishing") s = L"마무리 중…";
    else if (a.totalSeconds > 0) {
        int pct = (int)std::lround(100.0 * std::min(a.doneSeconds, a.totalSeconds) / a.totalSeconds);
        s = L"파일 전사 " + std::to_wstring(pct) + L"% (" + clockText((long long)a.doneSeconds) + L" / " +
            clockText((long long)a.totalSeconds) + L")";
    } else {
        s = L"파일 전사 준비 중…";
    }
    if (a.count > 1) s += L" · 파일 " + std::to_wstring(a.index + 1) + L"/" + std::to_wstring(a.count);
    return s;
}

int layoutForm(int m, int y, int w);
void requestLists();
void poll();
void restoreFocus();

/** Total content height; positions every control shifted by -g.scrollY. */
int layout() {
    ensureFonts();
    RECT rc;
    GetClientRect(g.wnd, &rc);
    const int m = S(14), w = rc.right - rc.left - 2 * m;
    int y = m - g.scrollY;
    if (g.runningHeader) SetWindowPos(g.runningHeader, nullptr, m, y, w, S(20), SWP_NOZORDER), y += S(24);
    if (g.rows.empty()) {
        if (g.emptyLabel) SetWindowPos(g.emptyLabel, nullptr, m, y, w, S(20), SWP_NOZORDER);
        y += S(26);
    }
    const int stopW = S(52), pauseW = S(72), btnH = S(26), lineH = S(19), btnGap = S(6);
    for (const Row &r : g.rows) {
        int buttonsW = (r.stop ? stopW : 0) + (r.pause ? pauseW + btnGap : 0);
        int textW = buttonsW ? w - buttonsW - S(8) : w;
        SetWindowPos(r.title, nullptr, m, y, textW, lineH, SWP_NOZORDER);
        SetWindowPos(r.status, nullptr, m, y + lineH, textW, lineH, SWP_NOZORDER);
        int btnY = y + (2 * lineH - btnH) / 2;
        if (r.stop) SetWindowPos(r.stop, nullptr, m + w - stopW, btnY, stopW, btnH, SWP_NOZORDER);
        if (r.pause) SetWindowPos(r.pause, nullptr, m + w - stopW - btnGap - pauseW, btnY, pauseW, btnH, SWP_NOZORDER);
        y += 2 * lineH;
        if (r.text) {
            // the latest transcribed sentence, across the whole width under the buttons
            SetWindowPos(r.text, nullptr, m, y + S(3), w, lineH, SWP_NOZORDER);
            y += lineH + S(3);
        }
        y += S(10);
    }
    if (!g.rows.empty()) y -= S(4);
    return layoutForm(m, y + S(6), w) + g.scrollY + m;
}

void updateScrollBar() {
    bool need = g.contentH > g.viewH && g.viewH > 0;
    DWORD style = (DWORD)GetWindowLongPtrW(g.wnd, GWL_STYLE);
    bool has = (style & WS_VSCROLL) != 0;
    if (need != has) {
        SetWindowLongPtrW(g.wnd, GWL_STYLE, need ? (style | WS_VSCROLL) : (style & ~WS_VSCROLL));
        SetWindowPos(g.wnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    if (need) {
        SCROLLINFO si{sizeof si, SIF_RANGE | SIF_PAGE | SIF_POS};
        si.nMin = 0;
        si.nMax = std::max(0, g.contentH - 1);
        si.nPage = (UINT)std::max(1, g.viewH);
        si.nPos = g.scrollY;
        SetScrollInfo(g.wnd, SB_VERT, &si, TRUE);
    }
}

void scrollTo(int y) {
    int maxY = std::max(0, g.contentH - g.viewH);
    int next = std::clamp(y, 0, maxY);
    if (next == g.scrollY) return;
    g.scrollY = next;
    layout();
    updateScrollBar();
    RedrawWindow(g.wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

/** Sizes the window to its content (fixed width), clamping to the monitor work area with scroll when tall. */
void fitWindow() {
    UINT dpi = windowDpi();
    int clientW = scaled(kClientWidth, dpi);
    RECT wr;
    GetWindowRect(g.wnd, &wr);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(g.wnd, MONITOR_DEFAULTTONEAREST), &mi);
    DWORD style = (DWORD)GetWindowLongPtrW(g.wnd, GWL_STYLE), ex = (DWORD)GetWindowLongPtrW(g.wnd, GWL_EXSTYLE);
    RECT want{0, 0, clientW, 100};
    AdjustWindowRectExForDpi(&want, style & ~WS_VSCROLL, FALSE, ex, dpi);
    int baseFrameW = want.right - want.left, frameExtraH = (want.bottom - want.top) - 100;
    if (wr.right - wr.left != baseFrameW)
        SetWindowPos(g.wnd, nullptr, 0, 0, baseFrameW, wr.bottom - wr.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    int contentH = layout();
    int maxFrameH = std::max(S(300), (int)(mi.rcWork.bottom - mi.rcWork.top) - S(24));
    int maxClientH = std::max(S(240), maxFrameH - frameExtraH);
    bool needScroll = contentH > maxClientH;
    int viewH = needScroll ? maxClientH : contentH;
    int frameW = baseFrameW + (needScroll ? GetSystemMetricsForDpi(SM_CXVSCROLL, dpi) : 0);
    int h = viewH + frameExtraH;
    g.contentH = contentH;
    g.viewH = viewH;
    g.scrollY = needScroll ? std::clamp(g.scrollY, 0, std::max(0, contentH - viewH)) : 0;
    updateScrollBar();
    GetWindowRect(g.wnd, &wr);
    int top = std::clamp<int>(wr.bottom - h, mi.rcWork.top, std::max<int>(mi.rcWork.top, mi.rcWork.bottom - h));
    if (wr.bottom - wr.top != h || wr.right - wr.left != frameW || wr.top != top)
        SetWindowPos(g.wnd, nullptr, wr.left, top, frameW, h, SWP_NOZORDER | SWP_NOACTIVATE);
    g.contentH = layout();
    updateScrollBar();
    // Moved controls leave their old pixels behind otherwise (WS_CLIPCHILDREN keeps the parent
    // from painting under them while they move).
    RedrawWindow(g.wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

/** Rebuilds the rows when the set of activities (or which have a stop button) changed; else updates text. */
void refreshRows() {
    ensureFonts();
    std::wstring shape;
    // a live recording has 일시 정지/정지 buttons and a line for its latest sentence
    for (const Activity &a : g.activities) shape += a.key + (a.live() && !a.stopRequested ? L"|s;" : L"|;");
    if (!g.runningHeader) {
        g.runningHeader = makeChild(L"STATIC", L"진행 중", SS_LEFT | SS_NOPREFIX, ID_RUNNING_HEADER, g.boldFont);
        g.emptyLabel = makeChild(L"STATIC", L"진행 중인 작업이 없어요", SS_LEFT | SS_NOPREFIX, ID_EMPTY, g.font);
    }
    if (shape != g.rowsShape) {
        HWND focus = GetFocus();
        bool rowHadFocus = false;
        for (const Row &r : g.rows) rowHadFocus |= focus && (focus == r.stop || focus == r.pause);
        for (Row &r : g.rows) {
            for (HWND h : {r.title, r.status, r.stop, r.pause, r.text})
                if (h) DestroyWindow(h);
        }
        g.rows.clear();
        for (size_t i = 0; i < g.activities.size(); i++) {
            const Activity &a = g.activities[i];
            UINT base = ID_ROW_FIRST + (UINT)i * kRowIds;
            Row r;
            r.title = makeChild(L"STATIC", a.title.c_str(), SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, base, g.boldFont);
            r.status = makeChild(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, base + 1, g.font);
            if (a.live() && !a.stopRequested) {
                r.pause = makeChild(L"BUTTON", L"일시 정지", BS_PUSHBUTTON | WS_TABSTOP, base + ROW_PAUSE, g.font);
                r.stop = makeChild(L"BUTTON", L"정지", BS_PUSHBUTTON | WS_TABSTOP, base + ROW_STOP, g.font);
                r.text = makeChild(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, base + ROW_TEXT, g.font);
            }
            g.rows.push_back(r);
        }
        ShowWindow(g.emptyLabel, g.rows.empty() ? SW_SHOW : SW_HIDE);
        g.rowsShape = shape;
        if (rowHadFocus) restoreFocus();  // its 정지 button is gone
        fitWindow();
    }
    for (size_t i = 0; i < g.rows.size(); i++) {
        bool warn = false;
        setTextIfChanged(g.rows[i].title, g.activities[i].title.empty() ? L"(제목 없음)" : g.activities[i].title);
        setTextIfChanged(g.rows[i].status, statusText(g.activities[i], &warn));
        const Activity &a = g.activities[i];
        if (g.rows[i].pause) setTextIfChanged(g.rows[i].pause, a.pauseRequested ? L"재개" : L"일시 정지");
        if (g.rows[i].text)
            setTextIfChanged(g.rows[i].text, a.lastText.empty() ? L"전사된 문장이 여기에 나와요" : L"“" + a.lastText + L"”");
        if (warn != g.rows[i].warn) {
            g.rows[i].warn = warn;
            InvalidateRect(g.rows[i].status, nullptr, TRUE);
        }
    }
}

/** Puts the window in the lower right of the work area, next to the notification area. */
void placeNearTray() {
    RECT wr;
    GetWindowRect(g.wnd, &wr);
    MONITORINFO mi{sizeof mi};
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
    GetMonitorInfoW(MonitorFromWindow(taskbar ? taskbar : g.wnd, MONITOR_DEFAULTTOPRIMARY), &mi);
    int margin = S(12);
    int w = wr.right - wr.left, h = wr.bottom - wr.top;
    SetWindowPos(g.wnd, nullptr, mi.rcWork.right - w - margin, mi.rcWork.bottom - h - margin, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void showWindow() {
    // Not SW_SHOWNORMAL: on a process's first ShowWindow call Windows replaces SW_SHOWNORMAL with
    // the launcher's STARTUPINFO show state, which started the window minimized in testing.
    if (!IsWindowVisible(g.wnd)) {
        placeNearTray();
        requestLists();  // microphones may have changed while it was hidden
    }
    ShowWindow(g.wnd, SW_SHOW);
    if (IsIconic(g.wnd)) ShowWindow(g.wnd, SW_RESTORE);
    SetForegroundWindow(g.wnd);
    g.idleSince = 0;
}

void openDataFolder() {
    makeDirs(g.paths.dataDir);
    ShellExecuteW(g.wnd, L"open", g.paths.dataDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

/** Documents\Scriptorium: the recordings (<title>.wav) and their transcripts (<title>.txt). */
void openOutputFolder() {
    makeDirs(g.paths.outputDir);
    ShellExecuteW(g.wnd, L"open", g.paths.outputDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// ---- new-recording form -----------------------------------------------------------------

/** A program in the 프로그램 list: its exe (what `record --app` takes) and what is shown. */
struct AppItem {
    std::wstring exe, label;
};
/** An output device on which a program holds an audio session, and whether it is playing there. */
struct AppSessionDevice {
    std::wstring id;
    bool playing = false;
};
/** Raw program entry from `scriptorium devices`, before filtering by the selected output device. */
struct AppInfo {
    std::wstring exe, name, title;
    bool playing = false;
    std::vector<AppSessionDevice> devices;
};
void setAppItems(const std::vector<AppItem> &apps, bool keepMissing = true);
void updateAppsForSelectedSpeaker(bool keepMissing);

/** What the user picked last time, kept in <data>\gui.json. */
struct Settings {
    int source = 0;  // 0 microphone + computer audio, 1 computer audio only, 2 microphone only
    std::wstring outputDevice = L"default";
    std::wstring app;  // exe of the one program whose sound is recorded; empty = all programs
    std::wstring mic = L"default";
    std::wstring lang = L"ko";
    bool advanced = false;
};

struct Form {
    HWND header = nullptr;
    std::vector<HWND> labels;  // 제목, 소리, 마이크, 스피커, 프로그램, 언어, 화자 수, 시간 제한, 단어 힌트
    HWND title = nullptr, source = nullptr, mic = nullptr, output = nullptr, app = nullptr, appRefresh = nullptr, lang = nullptr;
    HWND advanced = nullptr, diarize = nullptr, speakers = nullptr, duration = nullptr, prompt = nullptr;
    HWND start = nullptr, transcribe = nullptr, clean = nullptr, status = nullptr;
    bool statusError = false;
    std::vector<std::wstring> micIds;     // parallel to the mic combo's items
    std::vector<std::wstring> outputIds;  // parallel to the speaker combo's items
    std::wstring defaultOutputId;         // endpoint id of Windows' default playback device
    std::vector<AppInfo> allApps;         // last loaded apps across all output devices
    std::vector<std::wstring> appExes;    // parallel to the program combo's items; "" = all programs
    bool starting = false;
    bool transcribing = false;
    bool cleaning = false;  // from choosing what to delete until it is done
    bool listsLoading = false;
    Settings settings;
    bool listsLoaded = false;  // the device lists came back at least once
    bool appsLoaded = false;   // the program list came back at least once
} form;

/** Focus for the window when it becomes active: the control that had it, else the title field. */
void restoreFocus() {
    HWND h = g.lastFocus;
    if (!h || !IsWindow(h) || !IsChild(g.wnd, h) || !IsWindowVisible(h) || !IsWindowEnabled(h)) h = form.title;
    if (h) SetFocus(h);
}

const wchar_t *kLanguages[][2] = {
    {L"ko", L"한국어"},
    {L"en", L"영어"},
    {L"ja", L"일본어"},
    {L"zh", L"중국어"},
    {L"auto", L"자동 감지"},
};
const wchar_t *kSources[] = {L"마이크 + 컴퓨터 소리", L"컴퓨터 소리만", L"마이크만"};

std::wstring windowText(HWND h) {
    int n = GetWindowTextLengthW(h);
    std::wstring s(n, L'\0');
    if (n) GetWindowTextW(h, s.data(), n + 1);
    // trim spaces at both ends
    size_t a = s.find_first_not_of(L" \t\r\n"), b = s.find_last_not_of(L" \t\r\n");
    return a == std::wstring::npos ? std::wstring() : s.substr(a, b - a + 1);
}

std::wstring settingsPath() { return joinPath(g.paths.dataDir, L"gui.json"); }

void loadSettings() {
    bool ok = false;
    std::string text = readFile(settingsPath(), &ok);
    Json j;
    if (!ok || !parseJson(text, j) || j.type != Json::Object) return;
    Settings &s = form.settings;
    s.source = std::clamp((int)j.number(L"source", 0), 0, 2);
    s.outputDevice = j.text(L"outputDevice", L"default");
    if (s.outputDevice.empty()) s.outputDevice = L"default";
    s.app = j.text(L"app");
    s.mic = j.text(L"mic", L"default");
    s.lang = j.text(L"lang", L"ko");
    s.advanced = j.flag(L"advanced");
}

void saveSettings() {
    const Settings &s = form.settings;
    std::string json = "{\"source\":" + std::to_string(s.source) +
                       ",\"outputDevice\":" + jsonString(s.outputDevice) +
                       ",\"app\":" + jsonString(s.app) +
                       ",\"mic\":" + jsonString(s.mic) +
                       ",\"lang\":" + jsonString(s.lang) + ",\"advanced\":" + (s.advanced ? "true" : "false") + "}\n";
    makeDirs(g.paths.dataDir);
    writeFileAtomic(settingsPath(), json);
}

void setFormStatus(const std::wstring &text, bool error) {
    form.statusError = error;
    SetWindowTextW(form.status, text.c_str());
    InvalidateRect(form.status, nullptr, TRUE);
    KillTimer(g.wnd, TIMER_CLEAR_STATUS);
    fitWindow();
}

void updateFormEnabled() {
    int source = (int)SendMessageW(form.source, CB_GETCURSEL, 0, 0);
    EnableWindow(form.mic, source != 1);     // computer audio only: no microphone to pick
    EnableWindow(form.output, source != 2);  // microphone only: no output device to pick
    EnableWindow(form.app, source != 2);     // microphone only: no program sound
    EnableWindow(form.appRefresh, source != 2 && !form.listsLoading);
    EnableWindow(form.start, !form.starting);
    if (form.transcribe) EnableWindow(form.transcribe, !form.transcribing);
    EnableWindow(form.clean, !form.cleaning);
}

void createForm() {
    ensureFonts();
    auto label = [](const wchar_t *text) {
        form.labels.push_back(makeChild(L"STATIC", text, SS_LEFT | SS_NOPREFIX | SS_CENTERIMAGE, ID_LABEL, g.font));
    };
    auto edit = [](UINT id, const wchar_t *cue, DWORD extra = 0) {
        HWND h = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | extra,
                                 0, 0, 0, 0, g.wnd, reinterpret_cast<HMENU>(static_cast<UINT_PTR>(id)), g.inst, nullptr);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g.font), FALSE);
        SendMessageW(h, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue));
        applyControlTheme(h);
        return h;
    };
    auto combo = [](UINT id, DWORD style) {
        return makeChild(L"COMBOBOX", L"", style | WS_TABSTOP | WS_VSCROLL, id, g.font);
    };

    form.header = makeChild(L"STATIC", L"새 녹음 (또는 파일 끌어다 놓기)", SS_LEFT | SS_NOPREFIX, ID_NEW_HEADER, g.boldFont);
    label(L"제목");
    form.title = edit(ID_TITLE, L"비워두면 날짜와 시간");
    label(L"소리");
    form.source = combo(ID_SOURCE, CBS_DROPDOWNLIST);
    for (const wchar_t *s : kSources) SendMessageW(form.source, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s));
    label(L"마이크");
    form.mic = combo(ID_MIC, CBS_DROPDOWNLIST);
    SendMessageW(form.mic, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"기본 마이크"));
    form.micIds = {L"default"};
    label(L"스피커");
    form.output = combo(ID_OUTPUT_DEVICE, CBS_DROPDOWNLIST);
    SendMessageW(form.output, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"기본 스피커"));
    form.outputIds = {L"default"};
    label(L"프로그램");
    form.app = combo(ID_APP, CBS_DROPDOWNLIST);
    form.appRefresh = makeChild(L"BUTTON", L"새로고침", BS_PUSHBUTTON | WS_TABSTOP, ID_APP_REFRESH, g.font);
    setAppItems({}, true);
    label(L"언어");
    form.lang = combo(ID_LANG, CBS_DROPDOWNLIST);
    for (auto &l : kLanguages) SendMessageW(form.lang, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(l[1]));
    form.advanced = makeChild(L"BUTTON", L"고급 설정", BS_AUTOCHECKBOX | WS_TABSTOP, ID_ADVANCED, g.font);
    // Off at every start of the app, and not kept in gui.json: it is asked for per recording.
    form.diarize = makeChild(L"BUTTON", L"화자 분리", BS_AUTOCHECKBOX | WS_TABSTOP, ID_DIARIZE, g.font);
    label(L"화자 수");
    form.speakers = edit(ID_SPEAKERS, L"자동", ES_NUMBER);
    label(L"시간 제한");
    form.duration = edit(ID_DURATION, L"없음 (예: 50m, 1h30m)");
    label(L"단어 힌트");
    form.prompt = edit(ID_PROMPT, L"전문 용어를 쉼표로 (예: 세마포어, LRU)");
    form.start = makeChild(L"BUTTON", L"녹음 시작", BS_DEFPUSHBUTTON | WS_TABSTOP, ID_START, g.font);
    form.transcribe = makeChild(L"BUTTON", L"파일 전사…", BS_PUSHBUTTON | WS_TABSTOP, ID_TRANSCRIBE, g.font);
    form.clean = makeChild(L"BUTTON", L"정리…", BS_PUSHBUTTON | WS_TABSTOP, ID_CLEAN, g.font);
    form.status = makeChild(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, ID_FORM_STATUS, g.font);

    const Settings &s = form.settings;
    SendMessageW(form.source, CB_SETCURSEL, s.source, 0);
    SendMessageW(form.mic, CB_SETCURSEL, 0, 0);
    SendMessageW(form.output, CB_SETCURSEL, 0, 0);
    int lang = 0;
    for (int i = 0; i < (int)std::size(kLanguages); i++)
        if (s.lang == kLanguages[i][0]) lang = i;
    SendMessageW(form.lang, CB_SETCURSEL, lang, 0);
    Button_SetCheck(form.advanced, s.advanced ? BST_CHECKED : BST_UNCHECKED);
    updateFormEnabled();
}

int layoutForm(int m, int y, int w) {
    if (!form.header) return y;
    const int labelW = S(68), fieldX = m + labelW, fieldW = w - labelW, rowH = S(26), gap = S(6);
    SetWindowPos(form.header, nullptr, m, y, w, S(20), SWP_NOZORDER);
    y += S(26);
    bool advanced = Button_GetCheck(form.advanced) == BST_CHECKED;
    HWND fields[] = {form.title, form.source, form.mic, form.output, form.app, form.lang};
    constexpr int kFields = (int)std::size(fields);
    for (int i = 0; i < kFields; i++) {
        SetWindowPos(form.labels[i], nullptr, m, y, labelW - S(6), rowH, SWP_NOZORDER);
        // a combo box's height includes its drop-down list
        bool isCombo = fields[i] != form.title;
        int fw = fieldW;
        if (fields[i] == form.app) {  // the refresh button sits at the end of the program row
            const int refreshW = S(72);
            fw -= refreshW + gap;
            SetWindowPos(form.appRefresh, nullptr, fieldX + fw + gap, y, refreshW, rowH, SWP_NOZORDER);
        }
        SetWindowPos(fields[i], nullptr, fieldX, y, fw, isCombo ? S(240) : rowH, SWP_NOZORDER);
        y += rowH + gap;
    }
    SetWindowPos(form.advanced, nullptr, fieldX, y, fieldW, S(22), SWP_NOZORDER);
    y += S(22) + gap;
    ShowWindow(form.diarize, advanced ? SW_SHOW : SW_HIDE);
    if (advanced) {
        SetWindowPos(form.diarize, nullptr, fieldX, y, fieldW, S(22), SWP_NOZORDER);
        y += S(22) + gap;
    }
    HWND extra[] = {form.speakers, form.duration, form.prompt};
    for (int i = 0; i < 3; i++) {
        bool show = advanced && (extra[i] != form.speakers || Button_GetCheck(form.diarize) == BST_CHECKED);
        ShowWindow(form.labels[kFields + i], show ? SW_SHOW : SW_HIDE);
        ShowWindow(extra[i], show ? SW_SHOW : SW_HIDE);
        if (!show) continue;
        SetWindowPos(form.labels[kFields + i], nullptr, m, y, labelW - S(6), rowH, SWP_NOZORDER);
        SetWindowPos(extra[i], nullptr, fieldX, y, i == 0 ? S(80) : fieldW, rowH, SWP_NOZORDER);
        y += rowH + gap;
    }
    y += S(4);
    const int startW = S(104), transW = S(96), cleanW = S(64), startH = S(30);
    SetWindowPos(form.clean, nullptr, m, y, cleanW, startH, SWP_NOZORDER);
    SetWindowPos(form.transcribe, nullptr, m + cleanW + gap, y, transW, startH, SWP_NOZORDER);
    SetWindowPos(form.start, nullptr, m + w - startW, y, startW, startH, SWP_NOZORDER);
    y += startH;
    if (GetWindowTextLengthW(form.status)) {
        // measure the status text so long errors wrap instead of being cut off
        std::wstring text = windowText(form.status);
        HDC dc = GetDC(form.status);
        HGDIOBJ old = SelectObject(dc, g.font);
        RECT r{0, 0, w, 0};
        DrawTextW(dc, text.c_str(), -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, old);
        ReleaseDC(form.status, dc);
        int h = std::min<int>(r.bottom, S(120));
        SetWindowPos(form.status, nullptr, m, y + S(8), w, h, SWP_NOZORDER);
        ShowWindow(form.status, SW_SHOW);
        y += S(8) + h;
    } else {
        ShowWindow(form.status, SW_HIDE);
    }
    return y;
}

// -- audio device and program lists, loaded off the UI thread through the CLI --

struct Lists {
    bool devicesOk = false;
    std::vector<std::pair<std::wstring, std::wstring>> mics;     // id, label
    std::wstring defaultMic;
    std::vector<std::pair<std::wstring, std::wstring>> outputs;  // id, label
    std::wstring defaultOutput;
    std::wstring defaultOutputId;
    bool appsOk = false;
    std::vector<AppInfo> apps;  // programs with an audio session, across all output devices
};

std::wstring lowerText(std::wstring s) {
    for (auto &c : s) c = (wchar_t)towlower(c);
    return s;
}

std::wstring selectedOutputId() {
    int cur = (int)SendMessageW(form.output, CB_GETCURSEL, 0, 0);
    return (cur >= 0 && cur < (int)form.outputIds.size()) ? form.outputIds[cur] : L"default";
}

std::wstring effectiveOutputId() {
    std::wstring id = selectedOutputId();
    return (id.empty() || id == L"default") ? form.defaultOutputId : id;
}

/**
 * Fills the program combo: 모든 프로그램, then `apps`. When `keepMissing` is true, the current
 * choice (before the first load, the saved one) stays selected even if not running right now.
 */
void setAppItems(const std::vector<AppItem> &apps, bool keepMissing) {
    std::wstring current = form.settings.app;
    int cur = (int)SendMessageW(form.app, CB_GETCURSEL, 0, 0);
    if (form.appsLoaded && cur >= 0 && cur < (int)form.appExes.size()) current = form.appExes[cur];
    SendMessageW(form.app, CB_RESETCONTENT, 0, 0);
    form.appExes = {L""};
    SendMessageW(form.app, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"모든 프로그램"));
    int sel = 0;
    auto add = [&](const std::wstring &exe, const std::wstring &label) {
        SendMessageW(form.app, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        if (lowerText(exe) == lowerText(current)) sel = (int)form.appExes.size();
        form.appExes.push_back(exe);
    };
    for (const AppItem &a : apps) add(a.exe, a.label);
    if (keepMissing && !current.empty() && sel == 0) add(current, current + L" (실행 중이 아님)");
    SendMessageW(form.app, CB_SETCURSEL, sel, 0);
    form.appsLoaded = form.appsLoaded || !apps.empty() || form.listsLoaded;
}

/** Filters `form.allApps` to programs with an audio session on the currently selected speaker. */
void updateAppsForSelectedSpeaker(bool keepMissing) {
    std::wstring targetDev = effectiveOutputId();
    struct Candidate {
        std::wstring exe, name, title;
        bool playing = false;
    };
    std::vector<Candidate> filtered;
    for (const AppInfo &a : form.allApps) {
        bool matched = false;
        bool playingOnDev = false;
        if (!targetDev.empty() && !a.devices.empty()) {
            for (const AppSessionDevice &d : a.devices) {
                if (d.id == targetDev) {
                    matched = true;
                    playingOnDev = playingOnDev || d.playing;
                }
            }
        } else if (a.devices.empty()) {
            // fallback if an older scriptorium-core did not report per-device sessions
            matched = true;
            playingOnDev = a.playing;
        }
        if (!matched) continue;
        // One item per exe on this output device: prefer one playing sound, then a window title.
        std::wstring key = lowerText(a.exe);
        auto it = std::find_if(filtered.begin(), filtered.end(),
                               [&](const Candidate &c) { return lowerText(c.exe) == key; });
        if (it == filtered.end()) {
            filtered.push_back({a.exe, a.name, a.title, playingOnDev});
        } else if ((playingOnDev && !it->playing) ||
                   (playingOnDev == it->playing && it->title.empty() && !a.title.empty())) {
            *it = {a.exe, a.name, a.title, playingOnDev};
        }
    }
    std::sort(filtered.begin(), filtered.end(), [](const Candidate &a, const Candidate &b) {
        if (a.playing != b.playing) return a.playing > b.playing;
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    std::vector<AppItem> items;
    items.reserve(filtered.size());
    for (const Candidate &c : filtered) {
        std::wstring label = c.name.empty() ? c.exe : c.name;
        if (!c.title.empty() && c.title != label) label += L" — " + c.title;
        if (!c.playing) label += L" (소리 없음)";
        items.push_back({c.exe, label});
    }
    setAppItems(items, keepMissing);
}

std::vector<std::wstring> cliArgs(std::initializer_list<std::wstring> rest) {
    std::vector<std::wstring> a = {g.paths.node, g.paths.cli};
    a.insert(a.end(), rest.begin(), rest.end());
    a.push_back(L"--data-dir");
    a.push_back(g.paths.dataDir);
    return a;
}

bool cliReady() { return fileExists(g.paths.node) && fileExists(g.paths.cli); }

void requestLists() {
    if (form.listsLoading || !cliReady()) return;
    form.listsLoading = true;
    if (form.appRefresh) EnableWindow(form.appRefresh, FALSE);
    std::vector<std::wstring> devices = cliArgs({L"devices"});
    HWND wnd = g.wnd;
    std::thread([wnd, devices] {
        auto *lists = new Lists();
        RunResult d = runAndCapture(devices, 30000);
        Json j;
        if (d.exitCode == 0 && parseJson(d.out, j)) {
            if (const Json *audio = j.get(L"audio"); audio && audio->type == Json::Array) {
                lists->devicesOk = true;
                for (const Json &dev : audio->arr) {
                    std::wstring id = dev.text(L"id");
                    std::wstring name = dev.text(L"name");
                    if (dev.flag(L"input")) {
                        if (dev.flag(L"default")) lists->defaultMic = name;
                        lists->mics.emplace_back(id, name + (dev.flag(L"muted") ? L" (음소거됨)" : L""));
                    } else if (dev.flag(L"output")) {
                        if (dev.flag(L"default")) {
                            lists->defaultOutput = name;
                            lists->defaultOutputId = id;
                        }
                        lists->outputs.emplace_back(id, name);
                    }
                }
            }
            if (const Json *apps = j.get(L"apps"); apps && apps->type == Json::Array) {
                lists->appsOk = true;
                for (const Json &app : apps->arr) {
                    AppInfo info;
                    info.exe = app.text(L"exe");
                    if (info.exe.empty()) continue;
                    info.name = app.text(L"name", info.exe);
                    info.title = app.text(L"title");
                    info.playing = app.flag(L"playing");
                    if (const Json *devs = app.get(L"devices"); devs && devs->type == Json::Array) {
                        for (const Json &sd : devs->arr) {
                            std::wstring id = sd.text(L"id");
                            if (!id.empty()) info.devices.push_back({id, sd.flag(L"playing")});
                        }
                    }
                    lists->apps.push_back(std::move(info));
                }
            }
        }
        if (!PostMessageW(wnd, WM_LISTS_LOADED, 0, reinterpret_cast<LPARAM>(lists))) delete lists;
    }).detach();
}

void applyLists(std::unique_ptr<Lists> lists) {
    form.listsLoading = false;
    bool firstLoad = !form.listsLoaded;
    bool outputKept = true;
    if (lists->devicesOk) {
        int micCur = std::max(0, (int)SendMessageW(form.mic, CB_GETCURSEL, 0, 0));
        std::wstring currentMic = micCur < (int)form.micIds.size() ? form.micIds[micCur] : L"default";
        if (firstLoad) currentMic = form.settings.mic;  // first load: the saved choice

        std::wstring currentOutput = firstLoad ? form.settings.outputDevice : selectedOutputId();
        form.listsLoaded = true;

        SendMessageW(form.mic, CB_RESETCONTENT, 0, 0);
        form.micIds = {L"default"};
        std::wstring defMic = lists->defaultMic.empty() ? L"기본 마이크" : L"기본 마이크 (" + lists->defaultMic + L")";
        SendMessageW(form.mic, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(defMic.c_str()));
        int micSel = 0;
        for (auto &[id, label] : lists->mics) {
            SendMessageW(form.mic, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
            if (id == currentMic) micSel = (int)form.micIds.size();
            form.micIds.push_back(id);
        }
        SendMessageW(form.mic, CB_SETCURSEL, micSel, 0);

        form.defaultOutputId = lists->defaultOutputId;
        SendMessageW(form.output, CB_RESETCONTENT, 0, 0);
        form.outputIds = {L"default"};
        std::wstring defOut =
            lists->defaultOutput.empty() ? L"기본 스피커" : L"기본 스피커 (" + lists->defaultOutput + L")";
        SendMessageW(form.output, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(defOut.c_str()));
        int outSel = 0;
        for (auto &[id, label] : lists->outputs) {
            SendMessageW(form.output, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
            if (id == currentOutput) outSel = (int)form.outputIds.size();
            form.outputIds.push_back(id);
        }
        outputKept = (currentOutput == L"default" || outSel != 0);
        SendMessageW(form.output, CB_SETCURSEL, outSel, 0);
    }
    if (lists->appsOk) {
        form.allApps = std::move(lists->apps);
        updateAppsForSelectedSpeaker(outputKept);
    } else if (lists->devicesOk) {
        updateAppsForSelectedSpeaker(outputKept);
    }
    updateFormEnabled();
}

// -- starting a recording --

constexpr DWORD kNameTakenExit = 3;  // `record` exit code when <title>.wav/.txt exists (src/output.js)

struct StartResult {
    bool ok = false;
    bool overwrite = false;   // this attempt was told to replace existing files
    bool nameTaken = false;   // exit code 3
    bool nameRecording = false;  // ...because a running recording uses the name (no overwriting that)
    std::wstring title, typed, message;
};

/** The CLI's error line without its "scriptorium: " prefix and usage hint. */
std::wstring cliError(const RunResult &r, const std::wstring &fallback = L"녹음을 시작하지 못했어요") {
    std::wstring err = wide(r.err);
    size_t i = err.rfind(L"scriptorium: ");
    if (i != std::wstring::npos) err = err.substr(i + 13);
    if (size_t hint = err.find(L"\nRun \"scriptorium help\""); hint != std::wstring::npos) err = err.substr(0, hint);
    while (!err.empty() && (err.back() == L'\n' || err.back() == L'\r')) err.pop_back();
    if (err.empty()) err = fallback + L" (종료 코드 " + std::to_wstring(r.exitCode) + L")";
    return err;
}

/**
 * Starts `record --detach` with the form's choices. Without a typed title the CLI names the
 * recording after its start time (and picks a free name). With overwrite, existing
 * <title>.wav/.txt files are replaced; that is only passed after the user agreed to it.
 */
void startRecording(bool overwrite = false) {
    if (form.starting) return;
    if (!cliReady()) {
        std::wstring what = !fileExists(g.paths.node) ? (g.paths.node.empty() ? L"node.exe (PATH에 없음)" : g.paths.node)
                                                      : g.paths.cli;
        setFormStatus(L"Scriptorium 명령줄 도구를 찾지 못했어요: " + what, true);
        return;
    }
    std::wstring typed = windowText(form.title);
    int source = std::max(0, (int)SendMessageW(form.source, CB_GETCURSEL, 0, 0));
    int micSel = std::max(0, (int)SendMessageW(form.mic, CB_GETCURSEL, 0, 0));
    std::wstring micId = micSel < (int)form.micIds.size() ? form.micIds[micSel] : L"default";
    if (!form.listsLoaded) micId = form.settings.mic;  // the list (with the saved choice) has not arrived yet
    std::wstring outputId = selectedOutputId();
    if (!form.listsLoaded) outputId = form.settings.outputDevice;
    int appSel = std::max(0, (int)SendMessageW(form.app, CB_GETCURSEL, 0, 0));
    std::wstring appExe = appSel < (int)form.appExes.size() ? form.appExes[appSel] : L"";
    int langSel = std::clamp((int)SendMessageW(form.lang, CB_GETCURSEL, 0, 0), 0, (int)std::size(kLanguages) - 1);
    bool advanced = Button_GetCheck(form.advanced) == BST_CHECKED;
    bool diarize = advanced && Button_GetCheck(form.diarize) == BST_CHECKED;
    std::wstring speakers = diarize ? windowText(form.speakers) : L"";
    std::wstring duration = advanced ? windowText(form.duration) : L"";
    std::wstring prompt = advanced ? windowText(form.prompt) : L"";
    if (!speakers.empty() && _wtoi(speakers.c_str()) < 2) {
        setFormStatus(L"화자 수는 2 이상의 숫자로 적거나 비워 주세요.", true);
        return;
    }

    std::vector<std::wstring> args = {g.paths.node, g.paths.cli, L"record", L"--detach", L"--data-dir", g.paths.dataDir,
                                      L"--lang", kLanguages[langSel][0]};
    if (!typed.empty()) args.insert(args.end(), {L"--title", typed});
    if (overwrite) args.push_back(L"--overwrite");
    if (source == 1) args.insert(args.end(), {L"--mic", L"none"});
    else args.insert(args.end(), {L"--mic", micId});
    if (source == 2) {
        args.push_back(L"--no-system");
    } else {
        if (!outputId.empty() && outputId != L"default") args.insert(args.end(), {L"--output-device", outputId});
        if (!appExe.empty()) args.insert(args.end(), {L"--app", appExe});
    }
    if (diarize) args.push_back(L"--diarize");
    if (!speakers.empty()) args.insert(args.end(), {L"--speakers", speakers});
    if (!duration.empty()) args.insert(args.end(), {L"--duration", duration});
    if (!prompt.empty()) args.insert(args.end(), {L"--prompt", prompt});

    form.settings = {source, outputId, appExe, micId, kLanguages[langSel][0], advanced};
    saveSettings();
    form.starting = true;
    updateFormEnabled();
    setFormStatus(L"녹음을 준비하는 중… (음성 인식 모델을 불러오느라 몇 초 걸려요)", false);

    HWND wnd = g.wnd;
    std::thread([wnd, args, typed, overwrite] {
        auto *res = new StartResult();
        res->title = typed;
        res->typed = typed;
        res->overwrite = overwrite;
        // `record --detach` returns once the recorder runs (it waits up to 90 s for that)
        RunResult r = runAndCapture(args, 120000);
        res->ok = r.started && r.exitCode == 0;
        if (!r.started) res->message = L"node.exe를 실행하지 못했어요";
        else if (!res->ok) {
            res->message = cliError(r);
            res->nameTaken = r.exitCode == kNameTakenExit;
            res->nameRecording = res->message.find(L"being recorded now") != std::wstring::npos;
        } else if (Json j; parseJson(r.out, j) && j.type == Json::Object && !j.text(L"title").empty()) {
            res->title = j.text(L"title");  // the CLI's title when none was typed
        }
        if (!PostMessageW(wnd, WM_START_DONE, 0, reinterpret_cast<LPARAM>(res))) delete res;
    }).detach();
}

int modalBox(const std::wstring &text, UINT flags, const wchar_t *caption = L"Scriptorium");

/** Puts the caret in the title field with its text selected, to type another name. */
void focusTitle() {
    SetFocus(form.title);
    SendMessageW(form.title, EM_SETSEL, 0, -1);
}

void onStartDone(std::unique_ptr<StartResult> res) {
    form.starting = false;
    updateFormEnabled();
    if (res->ok) {
        // the next recording gets its own title, unless one was typed while this one started
        if (windowText(form.title) == res->typed) SetWindowTextW(form.title, L"");
        setFormStatus(L"'" + res->title + L"' 녹음을 시작했어요", false);
        SetTimer(g.wnd, TIMER_CLEAR_STATUS, 6000, nullptr);
    } else if (res->nameTaken && res->nameRecording) {
        setFormStatus(L"'" + res->typed + L"' 제목으로 녹음하고 있어요. 다른 제목을 적어 주세요.", true);
        focusTitle();
    } else if (res->nameTaken && !res->overwrite) {
        setFormStatus(L"", false);
        std::wstring text = L"'" + res->typed + L"' 녹음이 이미 있어요.\n\n" +
                            L"덮어쓰면 이전 녹음 파일(.wav)과 전사본(.txt)이 새 녹음으로 바뀌어요.\n\n" +
                            L"예: 덮어쓰고 녹음 시작\n아니요: 제목 바꾸기";
        if (modalBox(text, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) {
            if (windowText(form.title) == res->typed) startRecording(true);
            return;
        }
        setFormStatus(L"다른 제목을 적어 주세요.", true);
        focusTitle();
    } else {
        setFormStatus(res->message, true);
    }
    poll();
}

// -- starting a file transcription (button or drag-and-drop) --

struct TranscribeResult {
    bool ok = false;
    bool overwrite = false;
    bool nameTaken = false;
    bool nameRecording = false;
    std::vector<std::wstring> files;
    std::wstring message;
};

/**
 * Starts `scriptorium transcribe <files...>` using the form's language/diarize/prompt options.
 * Waits briefly (1.5 s) so immediate errors such as a taken transcript name (exit 3) can be
 * handled interactively with an overwrite prompt while valid runs keep going in the background.
 */
void startTranscribeFiles(const std::vector<std::wstring> &files, bool overwrite = false) {
    if (files.empty() || form.transcribing) return;
    if (!cliReady()) {
        std::wstring what = !fileExists(g.paths.node) ? (g.paths.node.empty() ? L"node.exe (PATH에 없음)" : g.paths.node)
                                                      : g.paths.cli;
        setFormStatus(L"Scriptorium 명령줄 도구를 찾지 못했어요: " + what, true);
        return;
    }
    int langSel = std::clamp((int)SendMessageW(form.lang, CB_GETCURSEL, 0, 0), 0, (int)std::size(kLanguages) - 1);
    bool advanced = Button_GetCheck(form.advanced) == BST_CHECKED;
    bool diarize = advanced && Button_GetCheck(form.diarize) == BST_CHECKED;
    std::wstring speakers = diarize ? windowText(form.speakers) : L"";
    std::wstring prompt = advanced ? windowText(form.prompt) : L"";
    if (!speakers.empty() && _wtoi(speakers.c_str()) < 2) {
        setFormStatus(L"화자 수는 2 이상의 숫자로 적거나 비워 주세요.", true);
        return;
    }

    std::vector<std::wstring> args = {g.paths.node, g.paths.cli, L"transcribe"};
    for (const std::wstring &f : files) args.push_back(f);
    args.insert(args.end(), {L"--data-dir", g.paths.dataDir, L"--lang", kLanguages[langSel][0]});
    if (overwrite) args.push_back(L"--overwrite");
    if (diarize) args.push_back(L"--diarize");
    if (!speakers.empty()) args.insert(args.end(), {L"--speakers", speakers});
    if (!prompt.empty()) args.insert(args.end(), {L"--prompt", prompt});

    form.transcribing = true;
    updateFormEnabled();
    setFormStatus(files.size() == 1 ? L"'" + fileName(files[0]) + L"' 파일 전사를 시작하는 중…"
                                    : L"파일 " + std::to_wstring(files.size()) + L"개 전사를 시작하는 중…",
                  false);

    HWND wnd = g.wnd;
    std::thread([wnd, args, files, overwrite] {
        auto *res = new TranscribeResult();
        res->files = files;
        res->overwrite = overwrite;
        SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
        HANDLE err = tempCaptureFile(&sa);
        HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                 OPEN_EXISTING, 0, nullptr);
        std::wstring cmd = commandLine(args);
        STARTUPINFOW si{sizeof si};
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = nul;
        si.hStdOutput = nul;
        si.hStdError = err;
        PROCESS_INFORMATION pi{};
        if (err != INVALID_HANDLE_VALUE &&
            CreateProcessW(args[0].c_str(), cmd.data(), nullptr, nullptr, TRUE,
                           CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si, &pi)) {
            DWORD wait = WaitForSingleObject(pi.hProcess, 1500);
            if (wait == WAIT_TIMEOUT) {
                res->ok = true;
            } else {
                DWORD code = 1;
                GetExitCodeProcess(pi.hProcess, &code);
                if (code == 0) {
                    res->ok = true;
                } else {
                    RunResult r;
                    r.started = true;
                    r.exitCode = code;
                    r.err = readFromStart(err);
                    res->message = cliError(r, L"파일 전사를 시작하지 못했어요");
                    res->nameTaken = code == kNameTakenExit;
                    res->nameRecording = res->message.find(L"being recorded now") != std::wstring::npos;
                }
            }
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else {
            res->message = L"node.exe를 실행하지 못했어요";
        }
        if (err != INVALID_HANDLE_VALUE) CloseHandle(err);
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        if (!PostMessageW(wnd, WM_TRANSCRIBE_DONE, 0, reinterpret_cast<LPARAM>(res))) delete res;
    }).detach();
}

void onTranscribeDone(std::unique_ptr<TranscribeResult> res) {
    form.transcribing = false;
    updateFormEnabled();
    if (res->ok) {
        std::wstring msg = res->files.size() == 1 ? L"'" + fileName(res->files[0]) + L"' 전사를 시작했어요"
                                                  : L"파일 " + std::to_wstring(res->files.size()) + L"개 전사를 시작했어요";
        setFormStatus(msg, false);
        SetTimer(g.wnd, TIMER_CLEAR_STATUS, 6000, nullptr);
    } else if (res->nameTaken && res->nameRecording) {
        setFormStatus(L"같은 이름으로 진행 중인 작업이 있어 전사를 시작하지 못했어요.", true);
    } else if (res->nameTaken && !res->overwrite) {
        setFormStatus(L"", false);
        std::wstring text = L"같은 이름의 전사본(.txt) 파일이 이미 있어요.\n\n"
                            L"기존 전사본을 덮어쓰고 파일 전사를 시작할까요?";
        if (modalBox(text, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2, L"Scriptorium 파일 전사") == IDYES) {
            startTranscribeFiles(res->files, true);
            return;
        }
        setFormStatus(L"전사를 취소했어요.", false);
        SetTimer(g.wnd, TIMER_CLEAR_STATUS, 4000, nullptr);
    } else if (res->message.rfind(L"Empty file (0 bytes)", 0) == 0) {
        // e.g. a cloud-drive recording that never finished syncing
        setFormStatus(L"빈 파일(0바이트)이라 전사할 수 없어요. 파일이 끝까지 저장·동기화됐는지 확인해 주세요.", true);
    } else {
        setFormStatus(res->message, true);
    }
    poll();
}

void pickTranscribeFiles() {
    if (form.transcribing) return;
    std::vector<wchar_t> buf(32768, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = g.wnd;
    ofn.lpstrFilter =
        L"오디오·비디오 파일\0*.m4a;*.mp3;*.wav;*.mp4;*.mkv;*.mov;*.flac;*.aac;*.ogg;*.wma;*.webm;*.avi;*.wmv;*.opus\0"
        L"모든 파일 (*.*)\0*.*\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = (DWORD)buf.size();
    ofn.lpstrTitle = L"전사할 오디오·비디오 파일 선택";
    ofn.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    g.modal = true;
    BOOL ok = GetOpenFileNameW(&ofn);
    g.modal = false;
    if (!ok || !IsWindow(g.wnd)) return;
    std::vector<std::wstring> files;
    const wchar_t *p = buf.data();
    std::wstring first = p;
    p += first.size() + 1;
    if (*p == L'\0') {
        if (fileExists(first)) files.push_back(first);
    } else {
        while (*p) {
            std::wstring name = p;
            std::wstring full = joinPath(first, name);
            if (fileExists(full)) files.push_back(full);
            p += name.size() + 1;
        }
    }
    if (!files.empty()) {
        showWindow();
        startTranscribeFiles(files);
    }
}

void onDropFiles(HDROP drop) {
    UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    std::vector<std::wstring> files;
    for (UINT i = 0; i < count; i++) {
        UINT len = DragQueryFileW(drop, i, nullptr, 0);
        if (!len) continue;
        std::wstring path(len, L'\0');
        DragQueryFileW(drop, i, path.data(), len + 1);
        if (fileExists(path)) files.push_back(std::move(path));
    }
    DragFinish(drop);
    if (!files.empty()) {
        showWindow();
        startTranscribeFiles(files);
    } else {
        setFormStatus(L"폴더가 아니라 오디오·비디오 파일을 끌어다 놓아 주세요.", true);
    }
}

// ---- reading the run folder ------------------------------------------------------------

/**
 * True when `pid` belongs to a process created after the work began: the writer died and Windows
 * reused its pid (a killed transcription leaves its file behind). The writer itself always
 * starts before it records startedAt; a minute of slack covers clock adjustments.
 */
bool startedAfter(DWORD pid, ULONGLONG startedMs) {
    if (!startedMs) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    FILETIME created, exited, kernel, user;
    bool ok = GetProcessTimes(h, &created, &exited, &kernel, &user) != FALSE;
    CloseHandle(h);
    return ok && fileTimeEpochMs(created) > startedMs + 60000;
}

bool readActivity(const std::wstring &file, const std::wstring &key, Activity &a) {
    bool ok = false;
    std::string text = readFile(file, &ok);
    Json j;
    if (!ok || !parseJson(text, j) || j.type != Json::Object) return false;
    a.key = key;
    a.recording = key.rfind(L"recording-", 0) == 0;
    a.pid = (DWORD)j.number(L"pid");
    a.title = j.text(L"title");
    a.startedMs = parseIsoMs(j.text(L"startedAt"));
    if (a.recording) {
        a.phase = j.text(L"phase", L"recording");  // state files from before 0.4 have no phase
        if (const Json *audio = j.get(L"audio")) {
            a.micMuted = audio->flag(L"microphoneMuted");
            a.micSilent = audio->flag(L"microphoneSilent");
            if (const Json *app = audio->get(L"app"); app && app->type == Json::Object) a.appName = app->text(L"name");
            a.appExited = audio->flag(L"appExited");
        }
        a.stopRequested = fileExists(joinPath(g.paths.runDir, key + L".stop"));
        a.pauseRequested = fileExists(joinPath(g.paths.runDir, key + L".pause"));
        a.paused = j.flag(L"paused");
        a.pausedAtMs = parseIsoMs(j.text(L"pausedAt"));
        a.pausedMs = j.number(L"pausedMs");
        a.lastText = j.text(L"lastText");
    } else {
        a.phase = j.text(L"phase", L"transcribing");
        a.totalSeconds = j.has(L"totalSeconds") ? j.number(L"totalSeconds") : -1;
        a.doneSeconds = j.number(L"doneSeconds");
        a.index = (int)j.number(L"index");
        a.count = std::max(1, (int)j.number(L"count", 1));
    }
    return a.pid != 0;
}

struct Finished {
    bool recording = false, ok = false;
    std::wstring title, error, textPath;
};

/** Scans <data>\run: running work into g.activities, and finished-*.json notices (which are consumed). */
std::vector<Finished> scanRunDir() {
    std::vector<Activity> found;
    std::vector<Finished> finished;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(joinPath(g.paths.runDir, L"*.json").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        ULONGLONG now = nowEpochMs();
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring name = fd.cFileName;
            if (name.size() < 6 || name.compare(name.size() - 5, 5, L".json") != 0) continue;
            std::wstring key = name.substr(0, name.size() - 5), file = joinPath(g.paths.runDir, name);
            if (key.rfind(L"recording-", 0) == 0 || key.rfind(L"transcribe-", 0) == 0) {
                Activity a;
                if (!readActivity(file, key, a)) continue;  // being written, or not ours
                if (!processAlive(a.pid) || startedAfter(a.pid, a.startedMs)) {
                    // its process died without cleaning up (as `status` does); a probe only looks
                    if (!g.probe) {
                        DeleteFileW(file.c_str());
                        DeleteFileW(joinPath(g.paths.runDir, key + L".stop").c_str());
                        DeleteFileW(joinPath(g.paths.runDir, key + L".pause").c_str());
                    }
                    continue;
                }
                found.push_back(std::move(a));
            } else if (key.rfind(L"finished-", 0) == 0 && !g.probe) {
                bool stale = g.firstPoll && now - fileTimeEpochMs(fd.ftLastWriteTime) > kStaleNoticeMs;
                bool ok = false;
                std::string text = readFile(file, &ok);
                Json j;
                if (ok && !stale && parseJson(text, j) && j.type == Json::Object) {
                    Finished fin;
                    fin.recording = j.text(L"kind") == L"recording";
                    fin.ok = j.flag(L"ok");
                    fin.title = j.text(L"title");
                    fin.error = j.text(L"error");
                    fin.textPath = j.text(L"textPath");
                    finished.push_back(std::move(fin));
                }
                if (ok) DeleteFileW(file.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    // Oldest first, so rows keep their order as work comes and goes.
    std::sort(found.begin(), found.end(), [](const Activity &a, const Activity &b) {
        return a.startedMs != b.startedMs ? a.startedMs < b.startedMs : a.key < b.key;
    });
    g.activities = std::move(found);
    g.firstPoll = false;
    return finished;
}

/**
 * Also puts the outcome in the window's status line: a toast can be held back (Do not disturb,
 * Focus), and a failure the user never sees looks like nothing happened.
 */
void showFinishedInWindow(const std::vector<Finished> &finished) {
    if (!form.status || form.starting || form.transcribing) return;
    int failed = (int)std::count_if(finished.begin(), finished.end(), [](const Finished &x) { return !x.ok; });
    std::wstring text;
    if (finished.size() == 1) {
        const Finished &fin = finished[0];
        std::wstring what = fin.recording ? L"녹음" : L"파일 전사";
        text = L"'" + fin.title + L"' " + what + (fin.ok ? L" 완료" : L" 실패");
        if (!fin.ok && !fin.error.empty()) text += L": " + fin.error;
    } else {
        text = std::to_wstring(finished.size()) + L"개 작업이 끝났어요";
        if (failed) text += L" · 실패 " + std::to_wstring(failed) + L"개";
    }
    setFormStatus(text, failed > 0);
    if (!failed) SetTimer(g.wnd, TIMER_CLEAR_STATUS, 8000, nullptr);
}

void announce(const std::vector<Finished> &finished) {
    if (finished.empty()) return;
    showFinishedInWindow(finished);
    if (finished.size() == 1) {
        const Finished &fin = finished[0];
        std::wstring what = fin.recording ? L"녹음" : L"파일 전사";
        if (fin.ok && !fin.textPath.empty()) {
            // "알고리즘 1주차.txt" — the file is what the user goes looking for
            g.lastNoticePath = fin.textPath;
            size_t slash = fin.textPath.find_last_of(L"\\/");
            std::wstring name = slash == std::wstring::npos ? fin.textPath : fin.textPath.substr(slash + 1);
            notify(what + L" 완료", fin.title + L" — 전사본을 " + name + L"(으)로 저장했어요 (클릭해 열기)");
        } else if (fin.ok) {
            g.lastNoticePath = g.paths.outputDir;
            notify(what + L" 완료", fin.title + L" — 노트에 저장했어요");
        } else {
            g.lastNoticePath.clear();
            notify(what + L" 실패", fin.title + (fin.error.empty() ? L"" : L": " + fin.error), true);
        }
        return;
    }
    int failed = (int)std::count_if(finished.begin(), finished.end(), [](const Finished &x) { return !x.ok; });
    g.lastNoticePath = failed < (int)finished.size() ? g.paths.outputDir : L"";
    std::wstring text;
    for (const Finished &fin : finished) text += (text.empty() ? L"" : L", ") + fin.title + (fin.ok ? L"" : L" (실패)");
    notify(std::to_wstring(finished.size()) + L"개 작업이 끝났어요" + (failed ? L" · 실패 " + std::to_wstring(failed) + L"개" : L""),
           text, failed > 0);
}

/** Announces a microphone problem, and a closed program, once per recording. */
void warnAboutMicrophones() {
    std::set<std::wstring> stillBad;
    for (const Activity &a : g.activities) {
        if (!a.live()) continue;
        if (a.micMuted || a.micSilent) {
            stillBad.insert(a.key);
            if (!g.warned.count(a.key)) {
                g.lastNoticePath.clear();
                notify(a.micMuted ? L"마이크가 음소거돼 있어요" : L"마이크 신호가 없어요",
                       a.title + L" — 마이크 소리가 녹음되지 않고 있어요. 음소거 키나 Windows 소리 설정을 확인하세요.", true);
            }
        }
        if (a.appExited) {
            std::wstring key = a.key + L"#app";  // stays set: a program does not come back to this recording
            stillBad.insert(key);
            if (!g.warned.count(key)) {
                g.lastNoticePath.clear();
                notify(a.appName + L"이(가) 종료됐어요",
                       a.title + L" — 이제 그 프로그램 소리는 녹음되지 않아요. 다시 열었다면 새 녹음을 시작하세요.", true);
            }
        }
    }
    g.warned = std::move(stillBad);
}

std::wstring tooltipText() {
    if (g.activities.empty()) return L"Scriptorium";
    int rec = liveRecordings();
    int other = (int)g.activities.size() - rec;
    std::wstring tip = L"Scriptorium";
    if (rec) tip += L" · 녹음 중 " + std::to_wstring(rec) + L"개";
    if (other) tip += L" · 전사 중 " + std::to_wstring(other) + L"개";
    if (g.activities.size() == 1) tip += L"\n" + g.activities[0].title;
    return tip;
}

/** Background mode (and "종료" while busy) ends by itself a little while after the last piece of work. */
void checkIdleExit() {
    // a start in flight, an open window or an open prompt keeps the app
    bool inUse = form.starting || form.transcribing || form.cleaning || g.modal || IsWindowVisible(g.wnd);
    if ((g.resident && !g.exitWhenIdle) || g.probe || busy() || inUse) {
        g.idleSince = 0;
        return;
    }
    ULONGLONG now = GetTickCount64();
    if (!g.idleSince) g.idleSince = now;
    else if (now - g.idleSince >= kIdleExitMs) DestroyWindow(g.wnd);
}

void poll() {
    if (!IsWindow(g.wnd)) return;
    std::vector<Finished> finished = scanRunDir();
    announce(finished);
    warnAboutMicrophones();
    TrayState state = liveRecordings() ? TrayState::Recording : busy() ? TrayState::Working : TrayState::Idle;
    setTray(state, tooltipText());
    refreshRows();
    checkIdleExit();
}

// ---- actions --------------------------------------------------------------------------

/** Asks a recording to stop, the same way `scriptorium stop` does: <data>\run\recording-<id>.stop. */
void stopRecording(const std::wstring &key) {
    HANDLE h = CreateFileW(joinPath(g.paths.runDir, key + L".stop").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
}

/** Pauses or resumes a recording, the same way `scriptorium pause|resume` does: recording-<id>.pause. */
void setRecordingPaused(const std::wstring &key, bool pause) {
    std::wstring file = joinPath(g.paths.runDir, key + L".pause");
    if (!pause) {
        DeleteFileW(file.c_str());
        return;
    }
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
}

void stopAllRecordings() {
    for (const Activity &a : g.activities)
        if (a.live()) stopRecording(a.key);
}

/**
 * "종료": quits at once when nothing runs. Otherwise the tray icon has to stay while work runs, so
 * it offers to stop the recordings and quit once everything has finished.
 */
int modalBox(const std::wstring &text, UINT flags, const wchar_t *caption) {
    g.modal = true;
    int r = MessageBoxW(g.wnd, text.c_str(), caption, flags | MB_SETFOREGROUND);
    g.modal = false;
    return r;
}

void requestExit() {
    if (form.starting) {
        // the recorder is about to start; quitting now would leave it running with no icon
        modalBox(L"녹음을 시작하는 중이에요. 시작된 뒤에 다시 종료해 주세요.", MB_OK | MB_ICONINFORMATION, L"Scriptorium 종료");
        return;
    }
    if (!busy()) {
        DestroyWindow(g.wnd);
        return;
    }
    int live = liveRecordings(), finishing = 0, files = 0;
    for (const Activity &a : g.activities) {
        if (a.recording && !a.live()) finishing++;
        else if (!a.recording) files++;
    }
    std::wstring text;
    if (live) text = L"녹음 " + std::to_wstring(live) + L"개를 정지하고, ";
    std::wstring waits;
    if (live || finishing) waits = L"녹음 전사";
    if (files) waits += (waits.empty() ? L"" : L"와 ") + std::wstring(L"파일 전사 ") + std::to_wstring(files) + L"개";
    text += waits + L"가 모두 끝나면 Scriptorium을 종료할까요?\n\n그때까지는 트레이 아이콘이 남아 있어요.";
    if (modalBox(text, MB_OKCANCEL | MB_ICONQUESTION, L"Scriptorium 종료") != IDOK || !IsWindow(g.wnd)) return;
    stopAllRecordings();
    g.exitWhenIdle = true;
    ShowWindow(g.wnd, SW_HIDE);
    poll();
}

// ---- cleaning up ----------------------------------------------------------------------

/** What `clean` found or deleted in one folder. */
struct CleanPart {
    bool asked = false;
    int count = 0, inUse = 0, failed = 0;
    double bytes = 0;
};

struct CleanResult {
    bool ok = false;
    bool preview = false;  // --dry-run: nothing was deleted
    std::wstring target;   // recordings | run | all
    CleanPart recordings, run;
    std::wstring message;

    int count() const { return recordings.count + run.count; }
    int inUse() const { return recordings.inUse + run.inUse; }
    int failed() const { return recordings.failed + run.failed; }
};

std::wstring sizeText(double bytes) {
    wchar_t buf[32];
    if (bytes >= 1e9) swprintf_s(buf, L"%.1f GB", bytes / 1e9);
    else if (bytes >= 1e6) swprintf_s(buf, L"%.1f MB", bytes / 1e6);
    else swprintf_s(buf, L"%.0f KB", std::ceil(bytes / 1e3));
    return buf;
}

CleanPart cleanPart(const Json &j, const wchar_t *name) {
    CleanPart p;
    const Json *o = j.get(name);
    if (!o || o->type != Json::Object) return p;
    auto length = [o](const wchar_t *key) {
        const Json *a = o->get(key);
        return a && a->type == Json::Array ? (int)a->arr.size() : 0;
    };
    p.asked = true;
    p.count = (int)o->number(L"count");
    p.bytes = o->number(L"bytes");
    p.inUse = length(L"inUse");
    p.failed = length(L"failed");
    return p;
}

/** Runs `clean <target>` off the UI thread; the CLI decides what is in use and leaves it. */
void runClean(const std::wstring &target, bool preview) {
    std::vector<std::wstring> args = cliArgs({L"clean", target});
    if (preview) args.push_back(L"--dry-run");
    HWND wnd = g.wnd;
    std::thread([wnd, args, target, preview] {
        auto *res = new CleanResult();
        res->target = target;
        res->preview = preview;
        RunResult r = runAndCapture(args, 120000);
        Json j;
        // exit code 1 with a result: some files could not be deleted (counted in failed)
        if (r.started && parseJson(r.out, j) && j.type == Json::Object) {
            res->ok = true;
            res->recordings = cleanPart(j, L"recordings");
            res->run = cleanPart(j, L"run");
        } else {
            res->message = r.started ? cliError(r, L"정리하지 못했어요") : L"node.exe를 실행하지 못했어요";
        }
        if (!PostMessageW(wnd, WM_CLEAN_DONE, 0, reinterpret_cast<LPARAM>(res))) delete res;
    }).detach();
}

/** Looks at what there is to delete first; onCleanDone then asks before deleting. */
void startClean(const std::wstring &target) {
    if (form.cleaning) return;
    if (!cliReady()) {
        modalBox(L"Scriptorium 명령줄 도구를 찾지 못했어요.", MB_OK | MB_ICONWARNING, L"Scriptorium 정리");
        return;
    }
    form.cleaning = true;
    updateFormEnabled();
    runClean(target, true);
}

void onCleanDone(std::unique_ptr<CleanResult> res) {
    const wchar_t *caption = L"Scriptorium 정리";
    auto done = [] {
        form.cleaning = false;
        updateFormEnabled();
    };
    std::wstring kept = res->inUse() ? L"\n작업 중인 항목 " + std::to_wstring(res->inUse()) + L"개는 그대로 " : L"";
    if (!res->ok) {
        modalBox(res->message, MB_OK | MB_ICONWARNING, caption);
    } else if (res->preview && !res->count()) {
        modalBox(L"지울 항목이 없어요." + (kept.empty() ? L"" : L"\n" + kept + L"둬요."), MB_OK | MB_ICONINFORMATION, caption);
    } else if (res->preview) {
        std::wstring text = L"다음 항목을 지울까요? 지우면 되돌릴 수 없어요.\n";
        if (res->recordings.count)
            text += L"\n• 이전 녹음 음성 (recordings): " + std::to_wstring(res->recordings.count) + L"개, " + sizeText(res->recordings.bytes);
        if (res->run.count)
            text += L"\n• 작업 기록 (run): " + std::to_wstring(res->run.count) + L"개, " + sizeText(res->run.bytes);
        text += L"\n";
        if (!kept.empty()) text += kept + L"둬요.";
        text += L"\n노트와 전사 내용은 지우지 않아요.";
        bool yes = modalBox(text, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2, caption) == IDOK;
        if (!IsWindow(g.wnd)) return;  // closed while the question was open
        if (yes) {
            runClean(res->target, false);
            return;  // still cleaning
        }
    } else {
        std::wstring text = std::to_wstring(res->count()) + L"개, " + sizeText(res->recordings.bytes + res->run.bytes) + L"를 지웠어요.";
        if (res->failed()) text += L"\n" + std::to_wstring(res->failed()) + L"개는 지우지 못했어요.";
        if (!kept.empty()) text += kept + L"뒀어요.";
        modalBox(text, MB_OK | (res->failed() ? MB_ICONWARNING : MB_ICONINFORMATION), caption);
    }
    if (IsWindow(g.wnd)) done();
}

// ---- start with Windows -----------------------------------------------------------------------

constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"Scriptorium";

/** True when HKCU\...\Run starts this exe (the installer's task and the menu write the same value). */
bool autostartEnabled() {
    wchar_t buf[MAX_PATH * 4];
    DWORD size = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS)
        return false;
    std::wstring value = buf, exe = exePath();
    CharLowerBuffW(value.data(), (DWORD)value.size());
    CharLowerBuffW(exe.data(), (DWORD)exe.size());
    return value.find(exe) != std::wstring::npos;  // another copy of Scriptorium does not count
}

void setAutostart(bool on) {
    HKEY key;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;
    if (on) {
        std::wstring cmd = quoteArg(exePath()) + L" --tray";
        if (!g.dataDirArg.empty()) cmd += L" --data-dir " + quoteArg(g.paths.dataDir);
        RegSetValueExW(key, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE *>(cmd.c_str()),
                       (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(key, kRunValue);
    }
    RegCloseKey(key);
}

// ---- menu -----------------------------------------------------------------------------------

/** The choices of 정리, for the tray menu and the window's button. The folder names tell them from Documents\Scriptorium. */
void appendCleanItems(HMENU menu) {
    UINT flags = MF_STRING | (form.cleaning ? MF_GRAYED : MF_ENABLED);
    AppendMenuW(menu, flags, ID_CLEAN_RECORDINGS, L"이전 녹음 음성 비우기 (recordings)…");
    AppendMenuW(menu, flags, ID_CLEAN_RUN, L"작업 기록 비우기 (run)…");
    AppendMenuW(menu, flags, ID_CLEAN_ALL, L"모두 비우기…");
}

/** The window's 정리 button: its choices, opening above it. */
void showCleanMenu() {
    RECT rc;
    GetWindowRect(form.clean, &rc);
    HMENU menu = CreatePopupMenu();
    appendCleanItems(menu);
    TrackPopupMenuEx(menu, TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_LEFTBUTTON, rc.left, rc.top, g.wnd, nullptr);
    DestroyMenu(menu);
}

void showMenu(POINT pt) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, ID_SHOW, L"열기");
    AppendMenuW(menu, MF_STRING | (form.transcribing ? MF_GRAYED : MF_ENABLED), ID_TRANSCRIBE, L"파일 전사…");
    g.menuStopKeys.clear();
    for (const Activity &a : g.activities) {
        if (!a.live() || a.stopRequested) continue;
        if (g.menuStopKeys.empty()) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        std::wstring label = L"정지: " + a.title + L" (" + clockText(a.recordedSeconds(), true) + (a.paused ? L", 일시 정지됨)" : L")");
        // '&' would underline the next letter in a menu
        for (size_t i = 0; (i = label.find(L'&', i)) != std::wstring::npos; i += 2) label.insert(i, 1, L'&');
        AppendMenuW(menu, MF_STRING, ID_STOP_FIRST + (UINT)g.menuStopKeys.size(), label.c_str());
        g.menuStopKeys.push_back(a.key);
    }
    if (g.menuStopKeys.size() > 1) AppendMenuW(menu, MF_STRING, ID_STOP_ALL, L"녹음 모두 정지");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_OPEN_OUTPUT, L"녹음 폴더 열기");
    AppendMenuW(menu, MF_STRING, ID_OPEN_DATA, L"데이터 폴더 열기");
    HMENU cleanMenu = CreatePopupMenu();  // destroyed with its parent
    appendCleanItems(cleanMenu);
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(cleanMenu), L"정리");
    AppendMenuW(menu, MF_STRING | (autostartEnabled() ? MF_CHECKED : MF_UNCHECKED), ID_AUTOSTART, L"Windows 시작 시 실행");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_EXIT, L"종료");
    SetMenuDefaultItem(menu, ID_SHOW, FALSE);
    SetForegroundWindow(g.wnd);  // otherwise the menu does not close when clicking elsewhere
    UINT align = GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
    TrackPopupMenuEx(menu, align | TPM_BOTTOMALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, g.wnd, nullptr);
    PostMessageW(g.wnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

void onCommand(UINT id, UINT code) {
    if (id >= ID_STOP_FIRST && id < ID_STOP_FIRST + g.menuStopKeys.size()) {
        stopRecording(g.menuStopKeys[id - ID_STOP_FIRST]);
        poll();
        return;
    }
    size_t row = 0;
    if (rowPart(id, &row) == ROW_STOP) {  // a row's 정지 button
        if (row < g.activities.size() && g.activities[row].live()) stopRecording(g.activities[row].key);
        poll();
        return;
    }
    if (rowPart(id, &row) == ROW_PAUSE) {  // a row's 일시 정지 / 재개 button
        if (row < g.activities.size() && g.activities[row].live()) {
            const Activity &a = g.activities[row];
            setRecordingPaused(a.key, !a.pauseRequested);
        }
        poll();
        return;
    }
    switch (id) {
    case IDCANCEL: ShowWindow(g.wnd, SW_HIDE); break;  // Esc
    case IDOK:  // Enter
    case ID_START:
        if (code == BN_CLICKED) startRecording();
        break;
    case ID_TRANSCRIBE:
        if (code == BN_CLICKED) pickTranscribeFiles();
        break;
    case ID_SOURCE:
        if (code == CBN_SELCHANGE) updateFormEnabled();
        break;
    case ID_OUTPUT_DEVICE:
        if (code == CBN_SELCHANGE) updateAppsForSelectedSpeaker(false);
        break;
    case ID_APP_REFRESH:
        if (code == BN_CLICKED) requestLists();
        break;
    case ID_ADVANCED:
    case ID_DIARIZE:
        if (code == BN_CLICKED) fitWindow();
        break;
    case ID_SHOW: showWindow(); break;
    case ID_OPEN_DATA: openDataFolder(); break;
    case ID_OPEN_OUTPUT: openOutputFolder(); break;
    case ID_CLEAN:
        if (code == BN_CLICKED) showCleanMenu();
        break;
    case ID_CLEAN_RECORDINGS: startClean(L"recordings"); break;
    case ID_CLEAN_RUN: startClean(L"run"); break;
    case ID_CLEAN_ALL: startClean(L"all"); break;
    case ID_AUTOSTART: setAutostart(!autostartEnabled()); break;
    case ID_STOP_ALL:
        stopAllRecordings();
        poll();
        break;
    case ID_EXIT: requestExit(); break;
    }
}

// ---- run\app.json -------------------------------------------------------------------------------

/**
 * <data>\run\app.json says this app runs (src/tray.js reads it): recorders and transcriptions
 * start the app with --background while it is missing, so the tray icon is always there.
 */
std::wstring appFilePath() { return joinPath(g.paths.runDir, L"app.json"); }

void writeAppFile() {
    makeDirs(g.paths.runDir);
    writeFileAtomic(appFilePath(), "{\"pid\":" + std::to_string(GetCurrentProcessId()) + "}\n");
}

void removeAppFile() {
    Json j;
    if (parseJson(readFile(appFilePath()), j) && (DWORD)j.number(L"pid") == GetCurrentProcessId())
        DeleteFileW(appFilePath().c_str());
}

// ---- probe ------------------------------------------------------------------------------------

void writeProbe() {
    const Paths &p = g.paths;
    std::string json = "{\"ok\":true";
    json += ",\"pid\":" + std::to_string(GetCurrentProcessId());
    json += std::string(",\"tray\":") + (g.trayAdded ? "true" : "false");
    json += ",\"dpi\":" + std::to_string(windowDpi());
    json += ",\"exe\":" + jsonString(exePath());
    json += std::string(",\"packaged\":") + (p.packaged ? "true" : "false");
    json += ",\"root\":" + jsonString(p.root);
    json += ",\"node\":" + jsonString(p.node);
    json += std::string(",\"nodeFound\":") + (fileExists(p.node) ? "true" : "false");
    json += ",\"cli\":" + jsonString(p.cli);
    json += std::string(",\"cliFound\":") + (fileExists(p.cli) ? "true" : "false");
    json += ",\"dataDir\":" + jsonString(p.dataDir);
    json += ",\"outputDir\":" + jsonString(p.outputDir);
    json += std::string(",\"darkMode\":") + (g.darkMode ? "true" : "false");
    json += std::string(",\"dropAccept\":") + (((GetWindowLongPtrW(g.wnd, GWL_EXSTYLE) & WS_EX_ACCEPTFILES) != 0) ? "true" : "false");
    json += std::string(",\"hasOutputDevice\":") + (form.output != nullptr ? "true" : "false");
    json += ",\"activities\":[";
    for (size_t i = 0; i < g.activities.size(); i++) {
        const Activity &a = g.activities[i];
        bool warn = false;
        json += (i ? "," : "");
        json += "{\"key\":" + jsonString(a.key) + ",\"title\":" + jsonString(a.title) + ",\"phase\":" + jsonString(a.phase) +
                ",\"status\":" + jsonString(statusText(a, &warn)) + ",\"paused\":" + (a.paused ? "true" : "false") +
                ",\"lastText\":" + jsonString(a.lastText) + "}";
    }
    json += "]}\n";
    writeFileAtomic(g.probeFile, json);
}

// ---- window procedure -------------------------------------------------------------------

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g.taskbarCreated && msg == g.taskbarCreated) {
        g.trayAdded = false;  // Explorer restarted: the icon is gone until we add it again
        g.trayIconDpi = 0;
        addTrayIcon();
        return 0;
    }
    if (g.quitMessage && msg == g.quitMessage) {
        DestroyWindow(hwnd);
        return 0;
    }
    if (g.showMessage && msg == g.showMessage) {
        if (wp == 1) g.resident = true, g.exitWhenIdle = false;  // the user opened the app: it stays
        showWindow();
        return 0;
    }
    switch (msg) {
    case WM_TRAY:
        switch (LOWORD(lp)) {
        case WM_LBUTTONUP:
        case NIN_SELECT:
        case NIN_KEYSELECT:
            showWindow();
            return 0;
        case NIN_BALLOONUSERCLICK:
            if (!g.lastNoticePath.empty() && (fileExists(g.lastNoticePath) || dirExists(g.lastNoticePath))) {
                ShellExecuteW(g.wnd, L"open", g.lastNoticePath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                return 0;
            }
            showWindow();
            return 0;
        case WM_CONTEXTMENU:
            showMenu({GET_X_LPARAM(wp), GET_Y_LPARAM(wp)});
            return 0;
        }
        return 0;
    case WM_DROPFILES:
        onDropFiles(reinterpret_cast<HDROP>(wp));
        return 0;
    case WM_VSCROLL: {
        SCROLLINFO si{sizeof si, SIF_ALL};
        GetScrollInfo(hwnd, SB_VERT, &si);
        int next = g.scrollY;
        switch (LOWORD(wp)) {
        case SB_LINEUP: next -= S(24); break;
        case SB_LINEDOWN: next += S(24); break;
        case SB_PAGEUP: next -= std::max(S(24), g.viewH - S(24)); break;
        case SB_PAGEDOWN: next += std::max(S(24), g.viewH - S(24)); break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: next = si.nTrackPos; break;
        case SB_TOP: next = 0; break;
        case SB_BOTTOM: next = g.contentH; break;
        }
        scrollTo(next);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (g.contentH > g.viewH) {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            scrollTo(g.scrollY - MulDiv(delta, S(48), WHEEL_DELTA));
        }
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (lp && _wcsicmp(reinterpret_cast<const wchar_t *>(lp), L"ImmersiveColorSet") == 0) applyTheme();
        return 0;
    case WM_COMMAND:
        onCommand(LOWORD(wp), HIWORD(wp));
        return 0;
    case WM_TIMER:
        if (wp == TIMER_PROBE) {
            KillTimer(hwnd, TIMER_PROBE);
            writeProbe();
            DestroyWindow(hwnd);
        } else if (wp == TIMER_POLL) {
            poll();
        } else if (wp == TIMER_CLEAR_STATUS) {
            KillTimer(hwnd, TIMER_CLEAR_STATUS);
            if (!form.starting && !form.transcribing && !form.statusError) setFormStatus(L"", false);
        }
        return 0;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC dc = reinterpret_cast<HDC>(wp);
        HWND ctl = reinterpret_cast<HWND>(lp);
        UINT id = (UINT)GetDlgCtrlID(ctl);
        COLORREF bg = g.darkMode ? kDarkBg : GetSysColor(COLOR_WINDOW);
        COLORREF fg = g.darkMode ? kDarkText : GetSysColor(COLOR_WINDOWTEXT);
        COLORREF muted = g.darkMode ? kDarkMuted : GetSysColor(COLOR_GRAYTEXT);
        COLORREF warnColor = g.darkMode ? kDarkWarn : kLightWarn;
        SetBkColor(dc, bg);
        COLORREF color = fg;
        if (id == ID_EMPTY) color = muted;
        else if (id == ID_FORM_STATUS) color = form.statusError ? warnColor : muted;
        else if (size_t row = 0; rowPart(id, &row) == ROW_STATUS)
            color = g.rows[row].warn ? warnColor : muted;
        else if (rowPart(id, &row) == ROW_TEXT)
            color = muted;
        SetTextColor(dc, color);
        return reinterpret_cast<LRESULT>(g.darkMode && g.darkBgBrush ? g.darkBgBrush : GetSysColorBrush(COLOR_WINDOW));
    }
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        if (!g.darkMode) break;
        HDC dc = reinterpret_cast<HDC>(wp);
        SetBkColor(dc, kDarkEditBg);
        SetTextColor(dc, kDarkText);
        return reinterpret_cast<LRESULT>(g.darkEditBrush ? g.darkEditBrush : GetSysColorBrush(COLOR_WINDOW));
    }
    case WM_DPICHANGED: {  // moved to a monitor with a different scale
        const RECT *r = reinterpret_cast<const RECT *>(lp);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        g.trayIconDpi = 0;
        setTray(g.trayState, g.tip);
        ensureFonts();
        for (HWND c = GetWindow(hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
            UINT id = (UINT)GetDlgCtrlID(c);
            size_t row = 0;
            bool bold = id == ID_RUNNING_HEADER || id == ID_NEW_HEADER || rowPart(id, &row) == ROW_TITLE;
            SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? g.boldFont : g.font), TRUE);
        }
        fitWindow();
        return 0;
    }
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE) {
            HWND focus = GetFocus();
            if (focus && IsChild(hwnd, focus)) g.lastFocus = focus;
        } else {
            restoreFocus();
        }
        return 0;
    case WM_LISTS_LOADED:
        applyLists(std::unique_ptr<Lists>(reinterpret_cast<Lists *>(lp)));
        return 0;
    case WM_START_DONE:
        onStartDone(std::unique_ptr<StartResult>(reinterpret_cast<StartResult *>(lp)));
        return 0;
    case WM_CLEAN_DONE:
        onCleanDone(std::unique_ptr<CleanResult>(reinterpret_cast<CleanResult *>(lp)));
        return 0;
    case WM_TRANSCRIBE_DONE:
        onTranscribeDone(std::unique_ptr<TranscribeResult>(reinterpret_cast<TranscribeResult *>(lp)));
        return 0;
    case WM_CLOSE:
        ShowWindow(hwnd, SW_HIDE);  // closing hides; "종료" in the tray menu exits
        return 0;
    case WM_ERASEBKGND: {
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect(reinterpret_cast<HDC>(wp), &rc,
                 g.darkMode && g.darkBgBrush ? g.darkBgBrush : GetSysColorBrush(COLOR_WINDOW));
        return 1;
    }
    case WM_DESTROY:
        removeTrayIcon();
        if (g.darkBgBrush) DeleteObject(g.darkBgBrush), g.darkBgBrush = nullptr;
        if (g.darkEditBrush) DeleteObject(g.darkEditBrush), g.darkEditBrush = nullptr;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/**
 * --quit: asks every app window whose process runs this same exe file to close (any data folder),
 * and waits up to 10 s for those processes to end. Exit code 0 when none is left.
 */
int quitRunningCopies() {
    UINT quit = RegisterWindowMessageW(kQuitMessageName);
    std::wstring self = exePath();
    struct Ctx {
        UINT quit;
        std::wstring self;
        std::vector<HANDLE> procs;
    } ctx{quit, self, {}};
    EnumWindows(
        [](HWND w, LPARAM lp) -> BOOL {
            auto *c = reinterpret_cast<Ctx *>(lp);
            wchar_t cls[64];
            if (!GetClassNameW(w, cls, 64) || wcsncmp(cls, kClassPrefix, wcslen(kClassPrefix)) != 0) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(w, &pid);
            if (pid == GetCurrentProcessId()) return TRUE;
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
            if (!h) return TRUE;
            wchar_t image[MAX_PATH * 4];
            DWORD n = (DWORD)std::size(image);
            // the image path keeps the form the process was started with (maybe 8.3 short)
            if (QueryFullProcessImageNameW(h, 0, image, &n) && _wcsicmp(longPath(image).c_str(), c->self.c_str()) == 0) {
                PostMessageW(w, c->quit, 0, 0);
                c->procs.push_back(h);
            } else {
                CloseHandle(h);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    bool allGone = true;
    for (HANDLE h : ctx.procs) {
        allGone &= WaitForSingleObject(h, 10000) == WAIT_OBJECT_0;
        CloseHandle(h);
    }
    return allGone ? 0 : 1;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    g.inst = inst;
    bool background = false, trayOnly = false;
    std::wstring dataDirArg;
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--probe" && i + 1 < argc) g.probeFile = argv[++i];
        else if (a == L"--data-dir" && i + 1 < argc) dataDirArg = argv[++i];
        else if (a == L"--background") background = true;
        else if (a == L"--tray") trayOnly = true;
        else if (a == L"--quit") {
            LocalFree(argv);
            return quitRunningCopies();
        }
    }
    LocalFree(argv);
    g.probe = !g.probeFile.empty();
    g.resident = !background && !g.probe;
    g.dataDirArg = dataDirArg;
    // Groups the app's notifications and a pinned shortcut under one identity (the installer's
    // shortcuts carry the same AppUserModelID).
    SetCurrentProcessExplicitAppUserModelID(L"Scriptorium.App");
    g.paths = resolvePaths(dataDirArg);

    g.showMessage = RegisterWindowMessageW(kShowMessageName);
    g.quitMessage = RegisterWindowMessageW(kQuitMessageName);
    const std::wstring windowClass = kClassPrefix + instanceSuffix(g.paths.dataDir);
    // A probe runs alongside a real instance, so it skips the single-instance check.
    HANDLE mutex = nullptr;
    if (!g.probe) {
        mutex = CreateMutexW(nullptr, TRUE, (kMutexPrefix + instanceSuffix(g.paths.dataDir)).c_str());
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            // Background launches only make sure the app runs; a user launch brings it forward.
            if (!background) {
                if (HWND other = FindWindowW(windowClass.c_str(), nullptr)) {
                    DWORD pid = 0;
                    GetWindowThreadProcessId(other, &pid);
                    AllowSetForegroundWindow(pid);
                    PostMessageW(other, g.showMessage, 1, 0);
                }
            }
            if (mutex) CloseHandle(mutex);
            return 0;
        }
    }

    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    enableDarkMenus();

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hIcon = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                             GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    wc.hIconSm = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = g.probe ? kProbeClass : windowClass.c_str();
    RegisterClassExW(&wc);

    g.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    // WS_EX_TOOLWINDOW keeps the window off the taskbar; the tray icon is the way in.
    // WS_EX_CONTROLPARENT lets Tab move between the buttons and fields.
    g.wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_CONTROLPARENT, wc.lpszClassName, L"Scriptorium",
                            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, kClientWidth,
                            300, nullptr, nullptr, inst, nullptr);
    if (!g.wnd) return 1;
    DragAcceptFiles(g.wnd, TRUE);
    // Lets Explorer's TaskbarCreated broadcast and drag-and-drop through UIPI if we ever run elevated.
    ChangeWindowMessageFilterEx(g.wnd, g.taskbarCreated, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(g.wnd, g.showMessage, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(g.wnd, g.quitMessage, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(g.wnd, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(g.wnd, 0x0049, MSGFLT_ALLOW, nullptr);  // WM_COPYGLOBALDATA

    addTrayIcon();
    if (!g.probe) writeAppFile();
    loadSettings();
    applyTheme();
    createForm();
    applyTheme();
    poll();  // builds the window's content and sizes it
    if (!g.probe) requestLists();
    SetTimer(g.wnd, TIMER_POLL, 1000, nullptr);
    if (g.probe) SetTimer(g.wnd, TIMER_PROBE, 3000, nullptr);
    else if (g.resident && !trayOnly) showWindow();

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(g.wnd, &m)) continue;  // Tab / Enter / Esc between controls
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    for (HICON i : g.trayIcons)
        if (i) DestroyIcon(i);
    if (!g.probe) removeAppFile();
    if (mutex) CloseHandle(mutex);
    return 0;
}
