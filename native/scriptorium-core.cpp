// scriptorium-core.exe - native helper for Scriptorium. Replaces Alt's closed native modules with
// Windows APIs and whisper.cpp:
//
//   scriptorium-core devices                       JSON list of audio endpoints
//   scriptorium-core documents-dir                 user's Documents folder path (UTF-8)
//   scriptorium-core decode <file>                 any audio/video file -> 16 kHz mono f32le on stdout
//                                         (Media Foundation; first stderr line: {"duration":s})
//   scriptorium-core apps                          JSON list of programs with an audio session (per output device)
//   scriptorium-core capture [--mic <id|default|none>] [--output-device <id|default>] [--no-system | --app <name.exe|pid>]
//                                         microphone + system audio (WASAPI loopback), mixed,
//                                         16 kHz mono f32le on stdout until stdin closes or "stop".
//                                         --output-device selects which playback device loopback captures
//                                         (and prefers an app instance on that device when paired with --app).
//                                         --app takes only that program's sound (process loopback,
//                                         its whole process tree) instead of everything played.
//   scriptorium-core whisper --model <file> [--lang ko] [--threads n] [--beam n] [--prompt text]
//                   [--no-gpu] [--gpu n]
//                                         persistent recognizer. Request on stdin:
//                                         "T <id> <offset_ms> <n_samples> [lang]\n" + n_samples float32;
//                                         reply on stdout: one JSON line per request.
//
// All diagnostics go to stderr as JSON lines. No network access anywhere.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <audiopolicy.h>
#include <audioclientactivationparams.h>
#include <tlhelp32.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "ggml-backend.h"
#include "whisper.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mmdevapi.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "user32.lib")

static const int SR = 16000;
static const double PI = 3.14159265358979323846;

// ---- small utilities --------------------------------------------------------------------------

static std::string utf8(const std::wstring &w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

static std::string jstr(const std::string &s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof b, "\\u%04x", c);
                    o += b;
                } else {
                    o += (char)c;
                }
        }
    }
    return o + "\"";
}

static void logj(const std::string &json) {
    fprintf(stderr, "%s\n", json.c_str());
    fflush(stderr);
}

static int fail(const std::string &msg, HRESULT hr = S_OK) {
    char b[32] = "";
    if (hr != S_OK) snprintf(b, sizeof b, " (0x%08lx)", (unsigned long)hr);
    logj("{\"error\":" + jstr(msg + b) + "}");
    return 1;
}

static void writeSamples(const float *p, size_t n) {
    if (n == 0) return;
    fwrite(p, sizeof(float), n, stdout);
    fflush(stdout);
}

static std::wstring exeDir() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf, n);
    return p.substr(0, p.find_last_of(L"\\/"));
}

template <class T> struct Com {
    T *p = nullptr;
    Com() = default;
    explicit Com(T *ptr) : p(ptr) {}
    Com(const Com &) = delete;
    Com &operator=(const Com &) = delete;
    ~Com() { if (p) p->Release(); }
    T **operator&() { return &p; }
    T *operator->() const { return p; }
    operator T *() const { return p; }
};

// ---- streaming resampler (windowed sinc, polyphase LUT) ----------------------------------------

class Resampler {
public:
    Resampler(int inRate, int outRate)
        : step_((double)std::max(1, inRate) / std::max(1, outRate)),
          cutoff_(std::min(1.0, (double)std::max(1, outRate) / std::max(1, inRate)) * 0.95) {
        if (step_ != 1.0) {
            table_.resize(PHASES + 1);
            for (int p = 0; p <= PHASES; p++) {
                double frac = (double)p / PHASES;
                double tmp[TAPS];
                double wsum = 0.0;
                for (int t = 0; t < TAPS; t++) {
                    int m = t - (H - 1);
                    double x = frac - (double)m;
                    double s = (std::fabs(x) < 1e-12) ? 1.0 : std::sin(PI * cutoff_ * x) / (PI * cutoff_ * x);
                    double w = 0.42 + 0.5 * std::cos(PI * x / H) + 0.08 * std::cos(2.0 * PI * x / H);
                    tmp[t] = cutoff_ * s * w;
                    wsum += tmp[t];
                }
                double inv = (wsum != 0.0) ? (1.0 / wsum) : 0.0;
                for (int t = 0; t < TAPS; t++) table_[p][t] = (float)(tmp[t] * inv);
            }
        }
    }
    // Appends resampled output of `in` (mono) to `out`.
    void process(const float *in, size_t n, std::vector<float> &out) {
        if (step_ == 1.0) {
            out.insert(out.end(), in, in + n);
            return;
        }
        buf_.insert(buf_.end(), in, in + n);
        for (;;) {
            long long center = (long long)std::floor(pos_);
            if (center + H >= (long long)buf_.size()) break;
            double frac = std::max(0.0, std::min(1.0, pos_ - (double)center));
            double fidx = frac * PHASES;
            int p = (int)fidx;
            if (p >= PHASES) {
                p = PHASES - 1;
                fidx = (double)PHASES;
            }
            float alpha = (float)(fidx - p);
            const float *c0 = table_[p].data();
            const float *c1 = table_[p + 1].data();
            long long startK = center - (H - 1);
            float acc0 = 0.f, acc1 = 0.f;
            if (startK >= 0) {
                const float *src = buf_.data() + startK;
                if (alpha == 0.f) {
                    for (int t = 0; t < TAPS; t++) acc0 += c0[t] * src[t];
                } else {
                    for (int t = 0; t < TAPS; t++) {
                        float v = src[t];
                        acc0 += c0[t] * v;
                        acc1 += c1[t] * v;
                    }
                }
            } else {
                for (int t = 0; t < TAPS; t++) {
                    long long k = startK + t;
                    float v = (k >= 0) ? buf_[(size_t)k] : 0.f;
                    acc0 += c0[t] * v;
                    acc1 += c1[t] * v;
                }
            }
            out.push_back(alpha == 0.f ? acc0 : acc0 + alpha * (acc1 - acc0));
            pos_ += step_;
        }
        // Advance read index and compact only when dead prefix is sizable (avoids O(n) memmove per call).
        long long keep = (long long)std::floor(pos_) - H;
        if (keep > (long long)head_) {
            head_ = (size_t)std::min<long long>(keep, (long long)buf_.size());
            if (head_ >= 4096 && head_ * 2 >= buf_.size()) {
                buf_.erase(buf_.begin(), buf_.begin() + (ptrdiff_t)head_);
                pos_ -= (double)head_;
                head_ = 0;
            }
        }
    }
    void flush(std::vector<float> &out) {
        if (step_ == 1.0) return;
        std::vector<float> pad(H * 2, 0.f);
        process(pad.data(), pad.size(), out);
    }

private:
    static const int H = 24;
    static const int TAPS = H * 2;
    static const int PHASES = 256;
    double step_, cutoff_;
    double pos_ = 0;
    size_t head_ = 0;
    std::vector<float> buf_;
    std::vector<std::array<float, TAPS>> table_;
};

// ---- devices ------------------------------------------------------------------------------------

static std::string deviceName(IMMDevice *d) {
    Com<IPropertyStore> ps;
    if (FAILED(d->OpenPropertyStore(STGM_READ, &ps))) return "";
    PROPVARIANT v;
    PropVariantInit(&v);
    std::string name;
    if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) name = utf8(v.pwszVal);
    PropVariantClear(&v);
    return name;
}

static std::string deviceId(IMMDevice *d) {
    LPWSTR id = nullptr;
    std::string s;
    if (SUCCEEDED(d->GetId(&id))) {
        s = utf8(id);
        CoTaskMemFree(id);
    }
    return s;
}

// Windows' mute switch for the endpoint (Sound settings, a mute key, a headset button). A muted
// microphone still opens and streams, but every sample is zero. 1 = muted, 0 = not, -1 = unknown.
// Only read for microphones: loopback taps the mix before the speaker's mute and volume, so a muted
// speaker still records normally and reporting it only invites a false alarm.
static int endpointMuted(IMMDevice *d) {
    Com<IAudioEndpointVolume> v;
    if (FAILED(d->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void **)&v))) return -1;
    BOOL m = FALSE;
    if (FAILED(v->GetMute(&m))) return -1;
    return m ? 1 : 0;
}

static std::string jmuted(int m) { return m < 0 ? "null" : m ? "true" : "false"; }

static int cmdDevices() {
    Com<IMMDeviceEnumerator> en;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (FAILED(hr)) return fail("cannot open audio devices", hr);
    std::string out = "[";
    bool first = true;
    for (EDataFlow flow : {eCapture, eRender}) {
        std::string def;
        Com<IMMDevice> d0;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(flow, eConsole, &d0))) def = deviceId(d0);
        Com<IMMDeviceCollection> col;
        if (FAILED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col))) continue;
        UINT n = 0;
        col->GetCount(&n);
        for (UINT i = 0; i < n; i++) {
            Com<IMMDevice> d;
            if (FAILED(col->Item(i, &d))) continue;
            std::string id = deviceId(d);
            out += std::string(first ? "" : ",") + "{\"id\":" + jstr(id) + ",\"name\":" + jstr(deviceName(d)) +
                   ",\"input\":" + (flow == eCapture ? "true" : "false") +
                   ",\"output\":" + (flow == eRender ? "true" : "false") +
                   ",\"default\":" + (id == def ? "true" : "false") +
                   (flow == eCapture ? ",\"muted\":" + jmuted(endpointMuted(d)) : std::string()) + "}";
            first = false;
        }
    }
    printf("%s]\n", out.c_str());
    return 0;
}

// ---- documents folder --------------------------------------------------------------------------

// Reads the user's Documents folder using the same registry lookup as scriptorium-app.cpp,
// falling back to SHGetKnownFolderPath so non-ASCII (e.g. Korean) paths are emitted as UTF-8.
static int cmdDocumentsDir() {
    wchar_t buf[MAX_PATH * 4]{};
    DWORD size = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders", L"Personal",
                     RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, buf, &size) == ERROR_SUCCESS &&
        buf[0]) {
        std::string out = utf8(buf);
        printf("%s\n", out.c_str());
        return 0;
    }
    PWSTR known = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &known)) && known && known[0]) {
        std::string out = utf8(known);
        CoTaskMemFree(known);
        printf("%s\n", out.c_str());
        return 0;
    }
    if (known) CoTaskMemFree(known);
    return fail("cannot determine Documents folder");
}

// ---- decode (Media Foundation) -----------------------------------------------------------------

static int cmdDecode(const std::wstring &path) {
    HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) return fail("Media Foundation is not available", hr);
    struct MfGuard {
        ~MfGuard() { MFShutdown(); }
    } mfGuard;
    Com<IMFSourceReader> reader;
    hr = MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader);
    if (FAILED(hr)) return fail("cannot open " + utf8(path), hr);
    reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    hr = reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
    if (FAILED(hr)) return fail("no audio track in " + utf8(path), hr);

    Com<IMFMediaType> want;
    hr = MFCreateMediaType(&want);
    if (FAILED(hr) || !want) return fail("cannot create audio media type", hr);
    want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    want->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
    hr = reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, want);
    if (FAILED(hr)) return fail("cannot decode the audio track (missing codec?)", hr);
    Com<IMFMediaType> cur;
    hr = reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur);
    if (FAILED(hr) || !cur) return fail("cannot inspect decoded audio format", hr);
    UINT32 channels = MFGetAttributeUINT32(cur, MF_MT_AUDIO_NUM_CHANNELS, 1);
    if (channels == 0) channels = 1;
    UINT32 rate = MFGetAttributeUINT32(cur, MF_MT_AUDIO_SAMPLES_PER_SECOND, SR);
    if (rate == 0) rate = SR;

    PROPVARIANT dur;
    PropVariantInit(&dur);
    double seconds = -1;
    if (SUCCEEDED(reader->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &dur)))
        seconds = dur.uhVal.QuadPart / 1e7;
    PropVariantClear(&dur);
    char b[160];
    snprintf(b, sizeof b, "{\"duration\":%.3f,\"sourceRate\":%u,\"channels\":%u}", seconds, rate, channels);
    logj(b);

    Resampler rs((int)rate, SR);
    std::vector<float> mono, out;
    for (;;) {
        DWORD flags = 0;
        Com<IMFSample> sample;
        hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, nullptr, &sample);
        if (FAILED(hr)) return fail("decoding failed", hr);
        if (sample) {
            Com<IMFMediaBuffer> buf;
            hr = sample->ConvertToContiguousBuffer(&buf);
            if (FAILED(hr) || !buf) return fail("cannot read decoded audio buffer", hr);
            BYTE *data = nullptr;
            DWORD len = 0;
            hr = buf->Lock(&data, nullptr, &len);
            if (FAILED(hr) || !data) return fail("cannot lock decoded audio buffer", hr);
            const float *f = (const float *)data;
            size_t frames = len / sizeof(float) / channels;
            mono.resize(frames);
            for (size_t i = 0; i < frames; i++) {
                float s = 0;
                for (UINT32 c = 0; c < channels; c++) s += f[i * channels + c];
                mono[i] = s / channels;
            }
            buf->Unlock();
            out.clear();
            rs.process(mono.data(), frames, out);
            writeSamples(out.data(), out.size());
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    out.clear();
    rs.flush(out);
    writeSamples(out.data(), out.size());
    return 0;
}

// ---- programs (audio sessions, process trees) -------------------------------------------------

struct Proc {
    DWORD parent = 0;
    std::wstring exe;
};

static std::wstring lower(std::wstring s) {
    for (auto &c : s) c = (wchar_t)towlower(c);
    return s;
}

static std::map<DWORD, Proc> processTable() {
    std::map<DWORD, Proc> t;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return t;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof e;
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e))
        t[e.th32ProcessID] = {e.th32ParentProcessID, e.szExeFile};
    CloseHandle(snap);
    return t;
}

// Topmost ancestor running the same program. Browsers and meeting apps play sound from a child
// process (Chrome's audio service, Teams' WebView), and capturing the root's tree takes all of it.
static DWORD rootOf(const std::map<DWORD, Proc> &t, DWORD pid) {
    auto self = t.find(pid);
    if (self == t.end()) return pid;
    std::wstring exe = lower(self->second.exe);
    DWORD cur = pid;
    for (int guard = 0; guard < 64; guard++) {
        auto p = t.find(t.at(cur).parent);
        if (p == t.end() || p->first == cur || p->first == 0 || lower(p->second.exe) != exe) break;
        cur = p->first;
    }
    return cur;
}

// "Google Chrome" for chrome.exe: the FileDescription of the program's version resource.
static std::string programName(DWORD pid, const std::wstring &exe) {
    std::string fallback = utf8(exe);
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return fallback;
    wchar_t path[MAX_PATH * 2];
    DWORD n = (DWORD)std::size(path);
    BOOL ok = QueryFullProcessImageNameW(h, 0, path, &n);
    CloseHandle(h);
    if (!ok) return fallback;
    DWORD dummy = 0, size = GetFileVersionInfoSizeW(path, &dummy);
    if (!size) return fallback;
    std::vector<BYTE> buf(size);
    if (!GetFileVersionInfoW(path, 0, size, buf.data())) return fallback;
    struct Translation { WORD lang, cp; } *tr = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", (void **)&tr, &len) || len < 4) return fallback;
    wchar_t key[64];
    swprintf(key, std::size(key), L"\\StringFileInfo\\%04x%04x\\FileDescription", tr->lang, tr->cp);
    wchar_t *desc = nullptr;
    if (!VerQueryValueW(buf.data(), key, (void **)&desc, &len) || len < 2 || !desc[0]) return fallback;
    return utf8(desc);
}

struct Program {
    DWORD pid = 0;  // root of the process tree
    std::wstring exe;
    bool playing = false;
    std::string title;  // a visible window's title, when it has one
    std::map<std::string, bool> devices;  // output device id -> active/playing on that device
};

// Programs with an audio session on any output device, one per process tree.
static std::vector<Program> listPrograms(const std::map<DWORD, Proc> &t) {
    std::map<DWORD, Program> byRoot;
    Com<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return {};
    Com<IMMDeviceCollection> col;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) return {};
    UINT nd = 0;
    col->GetCount(&nd);
    for (UINT i = 0; i < nd; i++) {
        Com<IMMDevice> d;
        Com<IAudioSessionManager2> mgr;
        Com<IAudioSessionEnumerator> sessions;
        if (FAILED(col->Item(i, &d)) ||
            FAILED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void **)&mgr)) ||
            FAILED(mgr->GetSessionEnumerator(&sessions)))
            continue;
        std::string devId = deviceId(d);
        int ns = 0;
        sessions->GetCount(&ns);
        for (int k = 0; k < ns; k++) {
            Com<IAudioSessionControl> c;
            Com<IAudioSessionControl2> c2;
            if (FAILED(sessions->GetSession(k, &c)) || FAILED(c->QueryInterface(IID_PPV_ARGS(&c2)))) continue;
            if (c2->IsSystemSoundsSession() == S_OK) continue;
            DWORD pid = 0;
            AudioSessionState st = AudioSessionStateInactive;
            if (c2->GetProcessId(&pid) != S_OK || pid == 0 || pid == GetCurrentProcessId()) continue;
            if (FAILED(c2->GetState(&st)) || st == AudioSessionStateExpired) continue;
            if (t.find(pid) == t.end()) continue;  // the process is gone; its session lingers for a while
            if (lower(t.at(pid).exe) == L"audiodg.exe") continue;  // Windows' own audio engine
            DWORD root = rootOf(t, pid);
            bool active = st == AudioSessionStateActive;
            Program &p = byRoot[root];
            p.pid = root;
            p.exe = t.at(root).exe;
            p.playing = p.playing || active;
            if (!devId.empty()) p.devices[devId] = p.devices[devId] || active;
        }
    }
    if (byRoot.empty()) return {};
    // Window titles, for telling two programs (or a browser tab) apart in a list.
    struct Ctx {
        const std::map<DWORD, Proc> *t;
        std::map<DWORD, Program> *byRoot;
    } ctx{&t, &byRoot};
    EnumWindows(
        [](HWND w, LPARAM lp) -> BOOL {
            auto &c = *(Ctx *)lp;
            if (!IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(w, &pid);
            auto it = c.byRoot->find(rootOf(*c.t, pid));
            if (it == c.byRoot->end() || !it->second.title.empty()) return TRUE;
            wchar_t text[256];
            int n = GetWindowTextW(w, text, (int)std::size(text));
            if (n > 0) it->second.title = utf8(std::wstring(text, n));
            return TRUE;
        },
        (LPARAM)&ctx);
    std::vector<Program> out;
    for (auto &kv : byRoot) out.push_back(kv.second);
    return out;
}

static int cmdApps() {
    auto t = processTable();
    std::string out = "[";
    bool first = true;
    for (const Program &p : listPrograms(t)) {
        std::vector<std::pair<std::string, bool>> devs(p.devices.begin(), p.devices.end());
        std::sort(devs.begin(), devs.end(), [](const auto &a, const auto &b) {
            return a.second != b.second ? a.second > b.second : a.first < b.first;
        });
        std::string devsJson = "[";
        for (size_t i = 0; i < devs.size(); i++) {
            devsJson += std::string(i ? "," : "") + "{\"id\":" + jstr(devs[i].first) +
                        ",\"playing\":" + (devs[i].second ? "true" : "false") + "}";
        }
        devsJson += "]";
        out += std::string(first ? "" : ",") + "{\"pid\":" + std::to_string(p.pid) + ",\"exe\":" + jstr(utf8(p.exe)) +
               ",\"name\":" + jstr(programName(p.pid, p.exe)) + ",\"title\":" + jstr(p.title) +
               ",\"playing\":" + (p.playing ? "true" : "false") + ",\"devices\":" + devsJson + "}";
        first = false;
    }
    printf("%s]\n", out.c_str());
    return 0;
}

// --app value -> the process tree to capture. A number is taken as that process; a name
// ("chrome.exe" or "chrome") as the root of its tree, preferring one on preferredDeviceId and playing sound.
static DWORD resolveApp(const std::wstring &arg, const std::string &preferredDeviceId, std::wstring &exe, std::string &err) {
    auto t = processTable();
    bool digits = !arg.empty() && arg.find_first_not_of(L"0123456789") == std::wstring::npos;
    if (digits) {
        DWORD pid = (DWORD)_wtoi64(arg.c_str());
        auto it = t.find(pid);
        if (pid == 0 || it == t.end()) {
            err = "no running process with id " + utf8(arg);
            return 0;
        }
        exe = it->second.exe;
        return pid;
    }
    std::wstring want = lower(arg);
    if (want.size() < 4 || want.compare(want.size() - 4, 4, L".exe") != 0) want += L".exe";
    std::vector<DWORD> roots;
    for (auto &kv : t)
        if (lower(kv.second.exe) == want && rootOf(t, kv.first) == kv.first) roots.push_back(kv.first);
    if (roots.empty()) {
        err = utf8(arg) + " is not running";
        return 0;
    }
    DWORD best = roots[0];
    int bestScore = 0;
    for (const Program &p : listPrograms(t)) {
        if (std::find(roots.begin(), roots.end(), p.pid) == roots.end()) continue;
        int score = 0;
        if (!preferredDeviceId.empty()) {
            auto dit = p.devices.find(preferredDeviceId);
            if (dit != p.devices.end()) score = dit->second ? 4 : 3;
        }
        if (score == 0) score = p.playing ? 2 : 1;
        if (score > bestScore) {
            best = p.pid;
            bestScore = score;
        }
    }
    exe = t.at(best).exe;
    return best;
}

// Completion of ActivateAudioInterfaceAsync, the only way to get a process-loopback client.
// Heap-allocated with standard COM reference counting so COM worker threads remain safe even
// after a wait timeout or right after SetEvent.
class Activation : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HRESULT hr = E_FAIL;
    IAudioClient *client = nullptr;
    ~Activation() {
        if (client) client->Release();
        if (done) CloseHandle(done);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IActivateAudioInterfaceCompletionHandler))
            *out = static_cast<IActivateAudioInterfaceCompletionHandler *>(this);
        else if (iid == __uuidof(IAgileObject))
            *out = static_cast<IAgileObject *>(this);
        else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation *op) override {
        HRESULT ahr = E_FAIL;
        IUnknown *u = nullptr;
        hr = op->GetActivateResult(&ahr, &u);
        if (SUCCEEDED(hr)) hr = ahr;
        if (SUCCEEDED(hr) && u) hr = u->QueryInterface(IID_PPV_ARGS(&client));
        if (u) u->Release();
        if (done) SetEvent(done);
        return S_OK;
    }

private:
    LONG ref_ = 1;
};

static HRESULT activateProcessLoopback(DWORD pid, IAudioClient **client) {
    AUDIOCLIENT_ACTIVATION_PARAMS ap{};
    ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    ap.ProcessLoopbackParams.TargetProcessId = pid;
    ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT pv{};
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof ap;
    pv.blob.pBlobData = (BYTE *)&ap;
    Com<Activation> done(new Activation());
    if (!done->done) return HRESULT_FROM_WIN32(GetLastError());
    Com<IActivateAudioInterfaceAsyncOperation> op;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv,
                                             done.p, &op);
    if (FAILED(hr)) return hr;
    if (WaitForSingleObject(done->done, 10000) != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if (FAILED(done->hr)) return done->hr;
    *client = done->client;
    done->client = nullptr;
    return S_OK;
}

// ---- capture (WASAPI) ---------------------------------------------------------------------------

struct Source {
    const char *label;
    bool loopback;
    Com<IAudioClient> client;
    Com<IAudioCaptureClient> cap;
    int channels = 1;
    bool isFloat = true;
    int bits = 32;
    std::unique_ptr<Resampler> rs;  // only when the device would not convert for us
    std::deque<float> q;
    bool alive = false;
    Com<IAudioEndpointVolume> vol;  // for the microphone's mute flag; null for loopback
    int muted = -1;
    ULONGLONG lastSignal = 0;  // last time a sample above -100 dBFS arrived (any real mic has noise)
    bool silent = false;       // reported as digitally silent

    int readMuted() {
        if (!vol) return -1;
        BOOL m = FALSE;
        return SUCCEEDED(vol->GetMute(&m)) ? (m ? 1 : 0) : -1;
    }

    HRESULT open(IMMDevice *dev) {
        if (!loopback) dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void **)&vol);
        muted = readMuted();
        return start([&](IAudioClient **c) { return dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)c); },
                     false);
    }

    // One program's sound (its whole process tree), whatever device it plays on.
    HRESULT openProcess(DWORD pid) {
        return start([&](IAudioClient **c) { return activateProcessLoopback(pid, c); }, true);
    }

    template <class Activate> HRESULT start(Activate activate, bool process) {
        HRESULT hr = activate(&client);
        if (FAILED(hr)) return hr;
        DWORD flags = loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
        // First choice: let Windows convert to 16 kHz mono float.
        WAVEFORMATEX f{};
        f.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        f.nChannels = 1;
        f.nSamplesPerSec = SR;
        f.wBitsPerSample = 32;
        f.nBlockAlign = 4;
        f.nAvgBytesPerSec = SR * 4;
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                flags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                2000000, 0, &f, nullptr);
        if (FAILED(hr)) {
            // Fallback: the device's mix format (a process-loopback client has none: 48 kHz stereo
            // float, which it always takes), converted here.
            client.p->Release();
            client.p = nullptr;
            hr = activate(&client);
            if (FAILED(hr)) return hr;
            WAVEFORMATEX *mix = nullptr;
            if (process) {
                mix = (WAVEFORMATEX *)CoTaskMemAlloc(sizeof(WAVEFORMATEX));
                *mix = {};
                mix->wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
                mix->nChannels = 2;
                mix->nSamplesPerSec = 48000;
                mix->wBitsPerSample = 32;
                mix->nBlockAlign = 8;
                mix->nAvgBytesPerSec = 48000 * 8;
            } else {
                hr = client->GetMixFormat(&mix);
                if (FAILED(hr)) return hr;
            }
            channels = mix->nChannels;
            bits = mix->wBitsPerSample;
            isFloat = mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                      (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                       ((WAVEFORMATEXTENSIBLE *)mix)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
            rs = std::make_unique<Resampler>((int)mix->nSamplesPerSec, SR);
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags | (process ? AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM : 0),
                                    2000000, 0, mix, nullptr);
            CoTaskMemFree(mix);
            if (FAILED(hr)) return hr;
        }
        hr = client->GetService(IID_PPV_ARGS(&cap));
        if (FAILED(hr)) return hr;
        hr = client->Start();
        alive = SUCCEEDED(hr);
        return hr;
    }

    // Moves available packets into q. Returns false when the device went away.
    bool poll() {
        if (!alive) return true;
        std::vector<float> mono, conv;
        for (;;) {
            UINT32 packet = 0;
            HRESULT hr = cap->GetNextPacketSize(&packet);
            if (FAILED(hr)) { alive = false; return false; }
            if (packet == 0) return true;
            BYTE *data = nullptr;
            UINT32 frames = 0;
            DWORD fl = 0;
            hr = cap->GetBuffer(&data, &frames, &fl, nullptr, nullptr);
            if (FAILED(hr)) { alive = false; return false; }
            mono.assign(frames, 0.f);
            if (!(fl & AUDCLNT_BUFFERFLAGS_SILENT)) {
                for (UINT32 i = 0; i < frames; i++) {
                    float s = 0;
                    for (int c = 0; c < channels; c++) {
                        size_t k = (size_t)i * channels + c;
                        if (isFloat) s += ((const float *)data)[k];
                        else if (bits == 16) s += ((const int16_t *)data)[k] / 32768.f;
                        else if (bits == 24) {
                            const BYTE *p = data + k * 3;
                            uint32_t u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
                            int32_t v = (int32_t)((u & 0x800000u) ? (u | 0xFF000000u) : u);
                            s += v / 8388608.f;
                        }
                        else if (bits == 32) s += ((const int32_t *)data)[k] / 2147483648.f;
                    }
                    mono[i] = s / channels;
                }
            }
            // A muted Realtek array sends ~1e-8 (-157 dBFS), not exact zeros; anything under
            // -100 dBFS is below one 16-bit step and no real microphone's noise floor is that low.
            for (float v : mono) {
                if (std::fabs(v) > 1e-5f) { lastSignal = GetTickCount64(); break; }
            }
            cap->ReleaseBuffer(frames);
            if (rs) {
                conv.clear();
                rs->process(mono.data(), mono.size(), conv);
                q.insert(q.end(), conv.begin(), conv.end());
            } else {
                q.insert(q.end(), mono.begin(), mono.end());
            }
        }
    }
};

static inline float softLimit(float v) {
    if (!std::isfinite(v)) return 0.f;
    constexpr float KNEE = 0.8f;
    constexpr float HEADROOM = 1.0f - KNEE;
    float a = std::fabs(v);
    if (a <= KNEE) return v;
    float y = KNEE + HEADROOM * std::tanh((a - KNEE) / HEADROOM);
    return std::copysign(std::min(1.0f, y), v);
}

static HRESULT getRenderDevice(IMMDeviceEnumerator *en, const std::wstring &outputArg, bool explicitDevice,
                               Com<IMMDevice> &dev, std::string &err) {
    HRESULT hr = explicitDevice ? en->GetDevice(outputArg.c_str(), &dev)
                                : en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    if (FAILED(hr)) {
        err = explicitDevice ? "output device not found" : "cannot capture system audio";
        return hr;
    }
    Com<IMMEndpoint> ep;
    EDataFlow flow = eRender;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&ep))) && SUCCEEDED(ep->GetDataFlow(&flow)) && flow != eRender) {
        err = "output device is not a playback device";
        return E_INVALIDARG;
    }
    DWORD state = 0;
    if (explicitDevice && SUCCEEDED(dev->GetState(&state)) && state != DEVICE_STATE_ACTIVE) {
        err = "output device is not active (" + deviceName(dev) + ")";
        return AUDCLNT_E_DEVICE_INVALIDATED;
    }
    return S_OK;
}

static int cmdCapture(const std::wstring &micArg, bool useSystem, const std::wstring &outputArg, const std::wstring &appArg) {
    bool useMic = micArg != L"none";
    if (!useMic && !useSystem) return fail("nothing to capture: microphone and system audio are both off");
    Com<IMMDeviceEnumerator> en;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (FAILED(hr)) return fail("cannot open audio devices", hr);

    bool explicitOutput = !outputArg.empty() && outputArg != L"default";
    Com<IMMDevice> outputDev;
    HRESULT outputHr = S_OK;
    std::string outputDevId;
    if (useSystem) {
        std::string outErr;
        outputHr = getRenderDevice(en, outputArg, explicitOutput, outputDev, outErr);
        if (FAILED(outputHr)) {
            if (explicitOutput) return fail(outErr, outputHr);
        } else {
            outputDevId = deviceId(outputDev);
        }
    }

    // --app: one program's sound takes the place of everything the computer plays.
    DWORD appPid = 0;
    std::wstring appExe;
    if (!appArg.empty()) {
        std::string err;
        appPid = resolveApp(appArg, outputDevId, appExe, err);
        if (!appPid) return fail(err);
    }

    Source mic{"microphone", false}, sys{"system", true};
    std::string micName, sysName;
    if (useMic) {
        Com<IMMDevice> d;
        hr = (micArg.empty() || micArg == L"default") ? en->GetDefaultAudioEndpoint(eCapture, eConsole, &d)
                                                      : en->GetDevice(micArg.c_str(), &d);
        if (FAILED(hr)) return fail("microphone not found", hr);
        micName = deviceName(d);
        hr = mic.open(d);
        if (FAILED(hr)) return fail("cannot start the microphone " + micName, hr);
    }
    std::string appJson = "null";
    if (appPid) {
        hr = sys.openProcess(appPid);
        // Not a fallback to everything played: the user asked for this program only.
        if (FAILED(hr)) return fail("cannot capture the sound of " + utf8(appExe), hr);
        appJson = "{\"pid\":" + std::to_string(appPid) + ",\"exe\":" + jstr(utf8(appExe)) +
                  ",\"name\":" + jstr(programName(appPid, appExe)) + "}";
    } else if (useSystem) {
        if (outputDev) {
            sysName = deviceName(outputDev);
            hr = sys.open(outputDev);
        } else {
            hr = outputHr;
        }
        if (FAILED(hr)) {
            if (explicitOutput) return fail("cannot capture the output device " + sysName, hr);
            if (!useMic) return fail("cannot capture system audio", hr);
            logj("{\"warning\":\"system audio unavailable, recording the microphone only\"}");
            useSystem = false;
        }
    }
    logj("{\"event\":\"started\",\"microphone\":" + (useMic ? jstr(micName) : std::string("null")) +
         ",\"system\":" + (useSystem && !appPid ? jstr(sysName) : std::string("null")) + ",\"app\":" + appJson +
         ",\"microphoneMuted\":" + (useMic ? jmuted(mic.muted) : std::string("null")) + "}");

    auto stop = std::make_shared<std::atomic<bool>>(false);
    std::thread watcher([stop] {
        char line[64];
        while (fgets(line, sizeof line, stdin)) {
            if (strncmp(line, "stop", 4) == 0) break;
        }
        *stop = true;
    });
    watcher.detach();

    const size_t MAX_SYS_BACKLOG = SR / 2;  // drop system audio that falls more than 0.5 s behind
    const ULONGLONG SILENT_MS = 10000;  // a live microphone never sends 10 s under -100 dBFS
    ULONGLONG start = GetTickCount64(), lastCheck = start;
    HANDLE appProc = appPid ? OpenProcess(SYNCHRONIZE, FALSE, appPid) : nullptr;
    mic.lastSignal = start;
    unsigned long long emitted = 0;
    std::vector<float> out;
    while (!*stop) {
        Sleep(10);
        ULONGLONG now = GetTickCount64();
        if (now - lastCheck >= 1000) {
            lastCheck = now;
            // A closed program leaves silence; the recording goes on until it is stopped.
            if (appProc && WaitForSingleObject(appProc, 0) == WAIT_OBJECT_0) {
                CloseHandle(appProc);
                appProc = nullptr;
                logj("{\"event\":\"app-exited\",\"exe\":" + jstr(utf8(appExe)) + "}");
            }
            // The microphone can be muted mid-recording; report each change.
            if (useMic) {
                int m = mic.readMuted();
                if (m >= 0 && m != mic.muted) {
                    mic.muted = m;
                    logj(std::string("{\"event\":\"mute\",\"source\":\"microphone\",\"muted\":") + jmuted(m) + "}");
                }
                bool silent = now - mic.lastSignal >= SILENT_MS;
                if (silent != mic.silent) {
                    mic.silent = silent;
                    logj(std::string("{\"event\":\"silent\",\"source\":\"microphone\",\"silent\":") +
                         (silent ? "true" : "false") + "}");
                }
            }
        }
        if (useMic && !mic.poll()) {
            if (appProc) CloseHandle(appProc);
            return fail("the microphone stopped (device removed?)");
        }
        if (useSystem && appPid && !sys.poll()) {
            // Keep the clock running on silence, as for a closed program.
            logj("{\"warning\":\"the program's sound stopped arriving; recording silence for it\"}");
            sys.alive = false;
        } else if (useSystem && !sys.poll()) {
            logj("{\"warning\":\"system audio stopped, continuing with the microphone\"}");
            useSystem = false;
            if (!useMic) {
                if (appProc) CloseHandle(appProc);
                return fail("system audio stopped");
            }
        }
        out.clear();
        if (useMic) {
            // Microphone is the clock; system audio is added where it has samples (Alt's mixer).
            size_t n = mic.q.size();
            out.resize(n);
            for (size_t i = 0; i < n; i++) {
                float v = mic.q.front();
                mic.q.pop_front();
                if (useSystem && !sys.q.empty()) {
                    v += sys.q.front();
                    sys.q.pop_front();
                }
                out[i] = softLimit(v);
            }
        } else {
            // Loopback delivers nothing while nothing plays: keep time with the wall clock,
            // 100 ms behind to let late packets arrive. Clamp large jumps (e.g. after PC sleep).
            const long long MAX_DUE = SR;
            ULONGLONG t = GetTickCount64();
            long long due = (long long)((t - start) * (SR / 1000)) - SR / 10 - (long long)emitted;
            if (due > MAX_DUE) {
                due = MAX_DUE;
                ULONGLONG expectedMs = (ULONGLONG)((emitted + (unsigned long long)due + SR / 10) / (SR / 1000));
                start = (t >= expectedMs) ? (t - expectedMs) : 0;
            }
            for (long long i = 0; i < due; i++) {
                float v = 0;
                if (!sys.q.empty()) {
                    v = sys.q.front();
                    sys.q.pop_front();
                }
                out.push_back(softLimit(v));
            }
        }
        while (sys.q.size() > MAX_SYS_BACKLOG) sys.q.pop_front();
        emitted += out.size();
        writeSamples(out.data(), out.size());
    }
    if (mic.alive) mic.client->Stop();
    if (sys.alive) sys.client->Stop();
    if (appProc) CloseHandle(appProc);
    char b[96];
    snprintf(b, sizeof b, "{\"event\":\"stopped\",\"seconds\":%.2f}", emitted / (double)SR);
    logj(b);
    return 0;
}

// ---- whisper ------------------------------------------------------------------------------------

struct FileCtx { FILE *f; };
static size_t rd(void *c, void *out, size_t n) { return fread(out, 1, n, ((FileCtx *)c)->f); }
static bool eofp(void *c) { return feof(((FileCtx *)c)->f) != 0; }
static void cls(void *c) { fclose(((FileCtx *)c)->f); }

static void quietLog(ggml_log_level, const char *, void *) {}

static bool readExact(void *dst, size_t n) {
    char *p = (char *)dst;
    while (n > 0) {
        size_t r = fread(p, 1, n, stdin);
        if (r == 0) return false;
        p += r;
        n -= r;
    }
    return true;
}

static int cmdWhisper(const std::wstring &model, const std::string &lang, int threads, int beam,
                      const std::string &prompt, bool useGpu, int gpu, bool verbose) {
    if (!verbose) whisper_log_set(quietLog, nullptr);
    ggml_backend_load_all_from_path(utf8(exeDir()).c_str());
    FILE *f = _wfopen(model.c_str(), L"rb");
    if (!f) return fail("cannot open model " + utf8(model));
    FileCtx fc{f};
    whisper_model_loader loader{&fc, rd, eofp, cls};
    whisper_context_params cp = whisper_context_default_params();
    cp.use_gpu = useGpu;
    cp.gpu_device = gpu;
    cp.flash_attn = useGpu;
    whisper_context *ctx = whisper_init_with_params(&loader, cp);
    if (!ctx) return fail("cannot load model " + utf8(model));
    const char *sysInfo = whisper_print_system_info();
    logj("{\"event\":\"ready\",\"multilingual\":" + std::string(whisper_is_multilingual(ctx) ? "true" : "false") +
         ",\"system\":" + jstr(sysInfo ? sysInfo : "") + "}");

    std::vector<float> pcm;
    char line[256];
    while (fgets(line, sizeof line, stdin)) {
        long long id = 0, offsetMs = 0, n = 0;
        char reqLang[16] = "";
        // Optional 5th field: a language for this request only (e.g. "auto" for a retry).
        if (sscanf(line, "T %lld %lld %lld %15s", &id, &offsetMs, &n, reqLang) < 3 || n < 0) {
            logj("{\"error\":\"bad request header\"}");
            continue;
        }
        pcm.resize((size_t)n);
        if (!readExact(pcm.data(), (size_t)n * sizeof(float))) break;
        std::string useLang = reqLang[0] ? reqLang : lang;

        whisper_full_params p = whisper_full_default_params(beam > 1 ? WHISPER_SAMPLING_BEAM_SEARCH : WHISPER_SAMPLING_GREEDY);
        if (beam > 1) p.beam_search.beam_size = beam;
        p.n_threads = threads;
        p.language = useLang.c_str();
        p.translate = false;
        p.no_context = true;  // chunks are independent; avoids repetition carried across chunks
        p.print_progress = p.print_realtime = p.print_special = p.print_timestamps = false;
        p.suppress_nst = true;
        p.token_timestamps = true;  // per-token times: tighter than segment times
        if (!prompt.empty()) p.initial_prompt = prompt.c_str();

        std::string out = "{\"id\":" + std::to_string(id);
        // Whisper needs at least ~1 s; pad short chunks with silence.
        if (pcm.size() < (size_t)SR) pcm.resize(SR + SR / 10, 0.f);
        if (whisper_full(ctx, p, pcm.data(), (int)pcm.size()) != 0) {
            out += ",\"error\":\"recognition failed\"}";
        } else {
            const char *langStr = whisper_lang_str(whisper_full_lang_id(ctx));
            out += ",\"lang\":" + jstr(langStr ? langStr : "") + ",\"segments\":[";
            int ns = whisper_full_n_segments(ctx);
            for (int i = 0; i < ns; i++) {
                long long t0 = whisper_full_get_segment_t0(ctx, i) * 10 + offsetMs;
                long long t1 = whisper_full_get_segment_t1(ctx, i) * 10 + offsetMs;
                // Span of the segment's text tokens (special tokens excluded), or -1.
                long long k0 = -1, k1 = -1;
                int nt = whisper_full_n_tokens(ctx, i);
                for (int j = 0; j < nt; j++) {
                    whisper_token_data td = whisper_full_get_token_data(ctx, i, j);
                    if (td.id >= whisper_token_eot(ctx) || td.t0 < 0 || td.t1 <= td.t0) continue;
                    if (k0 < 0 || td.t0 * 10 + offsetMs < k0) k0 = td.t0 * 10 + offsetMs;
                    if (td.t1 * 10 + offsetMs > k1) k1 = td.t1 * 10 + offsetMs;
                }
                char b[192];
                snprintf(b, sizeof b,
                         "{\"start\":%lld,\"end\":%lld,\"tokStart\":%lld,\"tokEnd\":%lld,\"noSpeech\":%.3f,\"text\":", t0,
                         t1, k0, k1, whisper_full_get_segment_no_speech_prob(ctx, i));
                const char *segText = whisper_full_get_segment_text(ctx, i);
                out += std::string(i ? "," : "") + b + jstr(segText ? segText : "") + "}";
            }
            out += "]}";
        }
        fprintf(stdout, "%s\n", out.c_str());
        fflush(stdout);
    }
    whisper_free(ctx);
    return 0;
}

// ---- main ---------------------------------------------------------------------------------------

int wmain(int argc, wchar_t **argv) {
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (argc < 2) return fail("usage: scriptorium-core devices | apps | documents-dir | decode <file> | capture [...] | whisper --model <file> [...]");
    std::wstring cmd = argv[1];
    auto opt = [&](const wchar_t *name, const std::wstring &def) {
        for (int i = 2; i + 1 < argc; i++)
            if (name == std::wstring(argv[i])) return std::wstring(argv[i + 1]);
        return def;
    };
    auto flag = [&](const wchar_t *name) {
        for (int i = 2; i < argc; i++)
            if (name == std::wstring(argv[i])) return true;
        return false;
    };
    if (cmd == L"devices") return cmdDevices();
    if (cmd == L"documents-dir") return cmdDocumentsDir();
    if (cmd == L"decode") return argc < 3 ? fail("decode needs a file") : cmdDecode(argv[2]);
    if (cmd == L"apps") return cmdApps();
    if (cmd == L"capture") {
        std::wstring output = opt(L"--output-device", L"");
        std::wstring app = opt(L"--app", L"");
        if (!output.empty() && flag(L"--no-system"))
            return fail("--output-device and --no-system cannot be used together");
        if (!app.empty() && flag(L"--no-system")) return fail("--app and --no-system cannot be used together");
        return cmdCapture(opt(L"--mic", L"default"), !flag(L"--no-system"), output, app);
    }
    if (cmd == L"whisper") {
        std::wstring model = opt(L"--model", L"");
        if (model.empty()) return fail("whisper needs --model");
        unsigned hw = std::thread::hardware_concurrency();
        int threads = _wtoi(opt(L"--threads", std::to_wstring(std::max(1u, std::min(16u, hw)))).c_str());
        return cmdWhisper(model, utf8(opt(L"--lang", L"auto")), threads, _wtoi(opt(L"--beam", L"5").c_str()),
                          utf8(opt(L"--prompt", L"")), !flag(L"--no-gpu"), _wtoi(opt(L"--gpu", L"0").c_str()),
                          flag(L"--verbose"));
    }
    return fail("unknown command");
}
