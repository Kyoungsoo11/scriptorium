// scriptorium-core.exe: devices, apps, documents-dir, Media Foundation decode, WASAPI capture, persistent Whisper.

#include "app/json.h"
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

using app::JObj;
using app::jsonEscape;
using app::lowerText;
using app::utf8;

static constexpr int SR = 16000;
static constexpr double PI = 3.14159265358979323846;

static void logj(const std::string &j) { fprintf(stderr, "%s\n", j.c_str()); fflush(stderr); }
static std::string jmuted(int m) { return m < 0 ? "null" : m ? "true" : "false"; }
static int fail(const std::string &msg, HRESULT hr = S_OK) {
    char b[32] = ""; if (hr != S_OK) snprintf(b, sizeof b, " (0x%08lx)", (unsigned long)hr);
    return (logj(JObj().str("error", msg + b).done()), 1);
}
static void writeSamples(const float *p, size_t n) { if (n) { fwrite(p, sizeof(float), n, stdout); fflush(stdout); } }

template <class T> struct Com {
    T *p = nullptr;
    Com() = default; explicit Com(T *ptr) : p(ptr) {}
    Com(const Com &) = delete; Com &operator=(const Com &) = delete;
    ~Com() { if (p) p->Release(); }
    T **operator&() { return &p; }
    T *operator->() const { return p; }
    operator T *() const { return p; }
};

// ---- streaming polyphase windowed-sinc resampler ----------------------------------------------

class Resampler {
public:
    Resampler(int inRate, int outRate)
        : step_((double)std::max(1, inRate) / std::max(1, outRate)),
          cutoff_(std::min(1.0, (double)std::max(1, outRate) / std::max(1, inRate)) * 0.95) {
        if (step_ == 1.0) return;
        table_.resize(PHASES + 1);
        for (int p = 0; p <= PHASES; p++) {
            double frac = (double)p / PHASES, tmp[TAPS], wsum = 0.0;
            for (int t = 0; t < TAPS; t++) {
                double x = frac - (double)(t - (H - 1));
                double s = std::fabs(x) < 1e-12 ? 1.0 : std::sin(PI * cutoff_ * x) / (PI * cutoff_ * x);
                wsum += (tmp[t] = cutoff_ * s * (0.42 + 0.5 * std::cos(PI * x / H) + 0.08 * std::cos(2.0 * PI * x / H)));
            }
            double inv = wsum != 0.0 ? 1.0 / wsum : 0.0;
            for (int t = 0; t < TAPS; t++) table_[p][t] = (float)(tmp[t] * inv);
        }
    }
    void process(const float *in, size_t n, std::vector<float> &out) {
        if (step_ == 1.0) { out.insert(out.end(), in, in + n); return; }
        buf_.insert(buf_.end(), in, in + n);
        for (;;) {
            long long center = (long long)std::floor(pos_);
            if (center + H >= (long long)buf_.size()) break;
            double fidx = std::clamp(pos_ - (double)center, 0.0, 1.0) * PHASES;
            int p = std::min((int)fidx, PHASES - 1);
            float alpha = (float)(fidx - p), acc0 = 0.f, acc1 = 0.f;
            const float *c0 = table_[p].data(), *c1 = table_[p + 1].data();
            long long startK = center - (H - 1);
            if (startK >= 0) {
                const float *src = buf_.data() + startK;
                if (alpha == 0.f) for (int t = 0; t < TAPS; t++) acc0 += c0[t] * src[t];
                else for (int t = 0; t < TAPS; t++) { float v = src[t]; acc0 += c0[t] * v; acc1 += c1[t] * v; }
            } else {
                for (int t = 0; t < TAPS; t++) { long long k = startK + t; float v = k >= 0 ? buf_[(size_t)k] : 0.f; acc0 += c0[t] * v; acc1 += c1[t] * v; }
            }
            out.push_back(alpha == 0.f ? acc0 : acc0 + alpha * (acc1 - acc0));
            pos_ += step_;
        }
        long long keep = (long long)std::floor(pos_) - H;
        if (keep > (long long)head_) {
            head_ = (size_t)std::min<long long>(keep, (long long)buf_.size());
            if (head_ >= 4096 && head_ * 2 >= buf_.size()) { buf_.erase(buf_.begin(), buf_.begin() + (ptrdiff_t)head_); pos_ -= (double)head_; head_ = 0; }
        }
    }
    void flush(std::vector<float> &out) { if (step_ != 1.0) { std::vector<float> pad(H * 2, 0.f); process(pad.data(), pad.size(), out); } }

private:
    static constexpr int H = 24, TAPS = H * 2, PHASES = 256;
    double step_, cutoff_, pos_ = 0; size_t head_ = 0;
    std::vector<float> buf_; std::vector<std::array<float, TAPS>> table_;
};

// ---- devices & documents folder ---------------------------------------------------------------

static std::string deviceName(IMMDevice *d) {
    Com<IPropertyStore> ps; PROPVARIANT v; PropVariantInit(&v); std::string name;
    if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) && SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) name = utf8(v.pwszVal);
    PropVariantClear(&v); return name;
}
static std::string deviceId(IMMDevice *d) { LPWSTR id = nullptr; std::string s; if (SUCCEEDED(d->GetId(&id))) { s = utf8(id); CoTaskMemFree(id); } return s; }
static int endpointMuted(IMMDevice *d) {
    Com<IAudioEndpointVolume> v; BOOL m = FALSE;
    return SUCCEEDED(d->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void **)&v)) && SUCCEEDED(v->GetMute(&m)) ? (m ? 1 : 0) : -1;
}

static int cmdDevices() {
    Com<IMMDeviceEnumerator> en; HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (FAILED(hr)) return fail("cannot open audio devices", hr);
    std::string out = "["; bool first = true;
    for (EDataFlow flow : {eCapture, eRender}) {
        std::string def; Com<IMMDevice> d0; Com<IMMDeviceCollection> col; UINT n = 0;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(flow, eConsole, &d0))) def = deviceId(d0);
        if (FAILED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col))) continue;
        col->GetCount(&n);
        for (UINT i = 0; i < n; i++) {
            Com<IMMDevice> d; if (FAILED(col->Item(i, &d))) continue;
            std::string id = deviceId(d);
            JObj o; o.str("id", id).str("name", deviceName(d)).flag("input", flow == eCapture).flag("output", flow == eRender).flag("default", id == def);
            if (flow == eCapture) o.raw("muted", jmuted(endpointMuted(d)));
            out += (first ? "" : ",") + o.done(); first = false;
        }
    }
    return (printf("%s]\n", out.c_str()), 0);
}

static int cmdDocumentsDir() {
    if (std::wstring reg = app::regStr(L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders", L"Personal"); !reg.empty())
        return (printf("%s\n", utf8(reg).c_str()), 0);
    PWSTR known = nullptr; HRESULT hr = SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &known);
    if (SUCCEEDED(hr) && known && known[0]) { std::string out = utf8(known); CoTaskMemFree(known); return (printf("%s\n", out.c_str()), 0); }
    if (known) CoTaskMemFree(known);
    return fail("cannot determine Documents folder");
}

// ---- decode (Media Foundation) ----------------------------------------------------------------

static int cmdDecode(const std::wstring &path) {
    HRESULT hr = MFStartup(MF_VERSION); if (FAILED(hr)) return fail("Media Foundation is not available", hr);
    struct MfGuard { ~MfGuard() { MFShutdown(); } } guard;
    Com<IMFSourceReader> reader; Com<IMFMediaType> want, cur;
    if (FAILED(hr = MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader))) return fail("cannot open " + utf8(path), hr);
    reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    if (FAILED(hr = reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE))) return fail("no audio track in " + utf8(path), hr);
    if (FAILED(hr = MFCreateMediaType(&want)) || !want) return fail("cannot create audio media type", hr);
    want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio); want->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
    if (FAILED(hr = reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, want))) return fail("cannot decode the audio track (missing codec?)", hr);
    if (FAILED(hr = reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur)) || !cur) return fail("cannot inspect decoded audio format", hr);
    UINT32 channels = std::max<UINT32>(1, MFGetAttributeUINT32(cur, MF_MT_AUDIO_NUM_CHANNELS, 1)), rate = MFGetAttributeUINT32(cur, MF_MT_AUDIO_SAMPLES_PER_SECOND, SR);
    if (!rate) rate = SR;
    PROPVARIANT dur; PropVariantInit(&dur);
    double seconds = SUCCEEDED(reader->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &dur)) ? dur.uhVal.QuadPart / 1e7 : -1;
    PropVariantClear(&dur);
    char b[160]; snprintf(b, sizeof b, "{\"duration\":%.3f,\"sourceRate\":%u,\"channels\":%u}", seconds, rate, channels); logj(b);

    Resampler rs((int)rate, SR); std::vector<float> mono, out;
    for (DWORD flags = 0; !(flags & MF_SOURCE_READERF_ENDOFSTREAM);) {
        Com<IMFSample> sample;
        if (FAILED(hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, nullptr, &sample))) return fail("decoding failed", hr);
        if (!sample) continue;
        Com<IMFMediaBuffer> buf; BYTE *data = nullptr; DWORD len = 0;
        if (FAILED(hr = sample->ConvertToContiguousBuffer(&buf)) || !buf) return fail("cannot read decoded audio buffer", hr);
        if (FAILED(hr = buf->Lock(&data, nullptr, &len)) || !data) return fail("cannot lock decoded audio buffer", hr);
        const float *f = (const float *)data; size_t frames = len / sizeof(float) / channels; mono.resize(frames);
        for (size_t i = 0; i < frames; i++) { float s = 0; for (UINT32 c = 0; c < channels; c++) s += f[i * channels + c]; mono[i] = s / channels; }
        buf->Unlock(); out.clear(); rs.process(mono.data(), frames, out); writeSamples(out.data(), out.size());
    }
    out.clear(); rs.flush(out); writeSamples(out.data(), out.size());
    return 0;
}

// ---- programs & process loopback --------------------------------------------------------------

struct Proc { DWORD parent = 0; std::wstring exe; };
struct Program { DWORD pid = 0; std::wstring exe; bool playing = false; std::string title; std::map<std::string, bool> devices; };

static std::map<DWORD, Proc> processTable() {
    std::map<DWORD, Proc> t; HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return t;
    PROCESSENTRY32W e{sizeof e};
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) t[e.th32ProcessID] = {e.th32ParentProcessID, e.szExeFile};
    return (CloseHandle(snap), t);
}

static DWORD rootOf(const std::map<DWORD, Proc> &t, DWORD pid) {
    auto self = t.find(pid); if (self == t.end()) return pid;
    std::wstring exe = lowerText(self->second.exe); DWORD cur = pid;
    for (int g = 0; g < 64; g++) {
        auto p = t.find(t.at(cur).parent);
        if (p == t.end() || p->first == cur || !p->first || lowerText(p->second.exe) != exe) break;
        cur = p->first;
    }
    return cur;
}

static std::string programName(DWORD pid, const std::wstring &exe) {
    std::string fb = utf8(exe); HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return fb;
    wchar_t path[MAX_PATH * 2]; DWORD n = (DWORD)std::size(path); BOOL ok = QueryFullProcessImageNameW(h, 0, path, &n); CloseHandle(h);
    DWORD dummy = 0, size = ok ? GetFileVersionInfoSizeW(path, &dummy) : 0; if (!size) return fb;
    std::vector<BYTE> buf(size); struct { WORD lang, cp; } *tr = nullptr; UINT len = 0; wchar_t key[64], *desc = nullptr;
    if (!GetFileVersionInfoW(path, 0, size, buf.data()) || !VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", (void **)&tr, &len) || len < 4) return fb;
    swprintf(key, std::size(key), L"\\StringFileInfo\\%04x%04x\\FileDescription", tr->lang, tr->cp);
    return VerQueryValueW(buf.data(), key, (void **)&desc, &len) && len >= 2 && desc[0] ? utf8(desc) : fb;
}

static std::vector<Program> listPrograms(const std::map<DWORD, Proc> &t) {
    std::map<DWORD, Program> byRoot; Com<IMMDeviceEnumerator> en; Com<IMMDeviceCollection> col; UINT nd = 0;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) || FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) return {};
    col->GetCount(&nd);
    for (UINT i = 0; i < nd; i++) {
        Com<IMMDevice> d; Com<IAudioSessionManager2> mgr; Com<IAudioSessionEnumerator> sessions; int ns = 0;
        if (FAILED(col->Item(i, &d)) || FAILED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void **)&mgr)) || FAILED(mgr->GetSessionEnumerator(&sessions))) continue;
        std::string devId = deviceId(d); sessions->GetCount(&ns);
        for (int k = 0; k < ns; k++) {
            Com<IAudioSessionControl> c; Com<IAudioSessionControl2> c2; DWORD pid = 0; AudioSessionState st = AudioSessionStateInactive;
            if (FAILED(sessions->GetSession(k, &c)) || FAILED(c->QueryInterface(IID_PPV_ARGS(&c2))) || c2->IsSystemSoundsSession() == S_OK) continue;
            if (c2->GetProcessId(&pid) != S_OK || !pid || pid == GetCurrentProcessId() || FAILED(c2->GetState(&st)) || st == AudioSessionStateExpired) continue;
            if (!t.count(pid) || lowerText(t.at(pid).exe) == L"audiodg.exe") continue;
            DWORD root = rootOf(t, pid); bool active = st == AudioSessionStateActive;
            Program &p = byRoot[root]; p.pid = root; p.exe = t.at(root).exe; p.playing |= active;
            if (!devId.empty()) p.devices[devId] |= active;
        }
    }
    if (byRoot.empty()) return {};
    struct Ctx { const std::map<DWORD, Proc> *t; std::map<DWORD, Program> *byRoot; } ctx{&t, &byRoot};
    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        auto &c = *(Ctx *)lp; if (!IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
        DWORD pid = 0; GetWindowThreadProcessId(w, &pid); auto it = c.byRoot->find(rootOf(*c.t, pid));
        if (it == c.byRoot->end() || !it->second.title.empty()) return TRUE;
        wchar_t text[256]; if (int n = GetWindowTextW(w, text, (int)std::size(text)); n > 0) it->second.title = utf8(std::wstring(text, n));
        return TRUE;
    }, (LPARAM)&ctx);
    std::vector<Program> out; for (auto &kv : byRoot) out.push_back(kv.second); return out;
}

static int cmdApps() {
    auto t = processTable(); std::string out = "["; bool first = true;
    for (const Program &p : listPrograms(t)) {
        std::vector<std::pair<std::string, bool>> devs(p.devices.begin(), p.devices.end());
        std::sort(devs.begin(), devs.end(), [](const auto &a, const auto &b) { return a.second != b.second ? a.second > b.second : a.first < b.first; });
        std::string dj = "[";
        for (size_t i = 0; i < devs.size(); i++) dj += (i ? "," : "") + JObj().str("id", devs[i].first).flag("playing", devs[i].second).done();
        out += (first ? "" : ",") + JObj().num("pid", p.pid).str("exe", p.exe).str("name", programName(p.pid, p.exe)).str("title", p.title).flag("playing", p.playing).raw("devices", dj + "]").done();
        first = false;
    }
    return (printf("%s]\n", out.c_str()), 0);
}

static DWORD resolveApp(const std::wstring &arg, const std::string &prefDev, std::wstring &exe, std::string &err) {
    auto t = processTable();
    if (!arg.empty() && arg.find_first_not_of(L"0123456789") == std::wstring::npos) {
        DWORD pid = (DWORD)_wtoi64(arg.c_str());
        return !pid || !t.count(pid) ? (err = "no running process with id " + utf8(arg), 0) : (exe = t.at(pid).exe, pid);
    }
    std::wstring want = lowerText(arg);
    if (want.size() < 4 || want.compare(want.size() - 4, 4, L".exe") != 0) want += L".exe";
    std::vector<DWORD> roots;
    for (auto &kv : t) if (lowerText(kv.second.exe) == want && rootOf(t, kv.first) == kv.first) roots.push_back(kv.first);
    if (roots.empty()) return (err = utf8(arg) + " is not running", 0);
    DWORD best = roots[0]; int bestScore = 0;
    for (const Program &p : listPrograms(t)) {
        if (std::find(roots.begin(), roots.end(), p.pid) == roots.end()) continue;
        int score = (!prefDev.empty() && p.devices.count(prefDev)) ? (p.devices.at(prefDev) ? 4 : 3) : (p.playing ? 2 : 1);
        if (score > bestScore) { best = p.pid; bestScore = score; }
    }
    return (exe = t.at(best).exe, best);
}

class Activation : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr); HRESULT hr = E_FAIL; IAudioClient *client = nullptr;
    ~Activation() { if (client) client->Release(); if (done) CloseHandle(done); }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = (ULONG)InterlockedDecrement(&ref_); if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IActivateAudioInterfaceCompletionHandler)) *out = static_cast<IActivateAudioInterfaceCompletionHandler *>(this);
        else if (iid == __uuidof(IAgileObject)) *out = static_cast<IAgileObject *>(this);
        else return (*out = nullptr, E_NOINTERFACE);
        return (AddRef(), S_OK);
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation *op) override {
        HRESULT ahr = E_FAIL; IUnknown *u = nullptr; hr = op->GetActivateResult(&ahr, &u);
        if (SUCCEEDED(hr)) hr = ahr; if (SUCCEEDED(hr) && u) hr = u->QueryInterface(IID_PPV_ARGS(&client));
        if (u) u->Release(); if (done) SetEvent(done); return S_OK;
    }
private:
    LONG ref_ = 1;
};

static HRESULT activateProcessLoopback(DWORD pid, IAudioClient **client) {
    AUDIOCLIENT_ACTIVATION_PARAMS ap{}; ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    ap.ProcessLoopbackParams = {pid, PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE};
    PROPVARIANT pv{}; pv.vt = VT_BLOB; pv.blob = {sizeof ap, (BYTE *)&ap};
    Com<Activation> done(new Activation()); if (!done->done) return HRESULT_FROM_WIN32(GetLastError());
    Com<IActivateAudioInterfaceAsyncOperation> op;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv, done.p, &op);
    if (FAILED(hr)) return hr;
    if (WaitForSingleObject(done->done, 10000) != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    return FAILED(done->hr) ? done->hr : (*client = done->client, done->client = nullptr, S_OK);
}

// ---- capture (WASAPI) -------------------------------------------------------------------------

static WAVEFORMATEX makeFloatFmt(DWORD rate, WORD ch) { return {WAVE_FORMAT_IEEE_FLOAT, ch, rate, rate * ch * 4, (WORD)(ch * 4), 32, 0}; }

struct Source {
    const char *label; bool loopback, isFloat = true, alive = false, silent = false;
    int channels = 1, bits = 32, muted = -1; ULONGLONG lastSignal = 0;
    Com<IAudioClient> client; Com<IAudioCaptureClient> cap; Com<IAudioEndpointVolume> vol;
    std::unique_ptr<Resampler> rs; std::deque<float> q;

    int readMuted() { BOOL m = FALSE; return vol && SUCCEEDED(vol->GetMute(&m)) ? (m ? 1 : 0) : -1; }
    HRESULT open(IMMDevice *dev) {
        if (!loopback) dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void **)&vol);
        muted = readMuted();
        return start([&](IAudioClient **c) { return dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)c); }, false);
    }
    HRESULT openProcess(DWORD pid) { return start([&](IAudioClient **c) { return activateProcessLoopback(pid, c); }, true); }

    template <class Activate> HRESULT start(Activate activate, bool process) {
        HRESULT hr = activate(&client); if (FAILED(hr)) return hr;
        DWORD flags = loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0; WAVEFORMATEX f = makeFloatFmt(SR, 1);
        if (FAILED(hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 2000000, 0, &f, nullptr))) {
            client.p->Release(); client.p = nullptr; if (FAILED(hr = activate(&client))) return hr;
            WAVEFORMATEX *mix = nullptr, procFmt = makeFloatFmt(48000, 2);
            if (!process && FAILED(hr = client->GetMixFormat(&mix))) return hr;
            const WAVEFORMATEX *use = process ? &procFmt : mix;
            channels = use->nChannels; bits = use->wBitsPerSample;
            isFloat = use->wFormatTag == WAVE_FORMAT_IEEE_FLOAT || (use->wFormatTag == WAVE_FORMAT_EXTENSIBLE && ((const WAVEFORMATEXTENSIBLE *)use)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
            rs = std::make_unique<Resampler>((int)use->nSamplesPerSec, SR);
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags | (process ? AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM : 0), 2000000, 0, use, nullptr);
            if (mix) CoTaskMemFree(mix); if (FAILED(hr)) return hr;
        }
        return FAILED(hr = client->GetService(IID_PPV_ARGS(&cap))) ? hr : (alive = SUCCEEDED(hr = client->Start()), hr);
    }

    bool poll() {
        if (!alive) return true;
        std::vector<float> mono, conv;
        for (UINT32 packet = 0, frames = 0;;) {
            BYTE *data = nullptr; DWORD fl = 0;
            if (FAILED(cap->GetNextPacketSize(&packet))) return (alive = false, false);
            if (!packet) return true;
            if (FAILED(cap->GetBuffer(&data, &frames, &fl, nullptr, nullptr))) return (alive = false, false);
            mono.assign(frames, 0.f);
            if (!(fl & AUDCLNT_BUFFERFLAGS_SILENT)) for (UINT32 i = 0; i < frames; i++) {
                float s = 0;
                for (int c = 0; c < channels; c++) {
                    size_t k = (size_t)i * channels + c;
                    if (isFloat) s += ((const float *)data)[k];
                    else if (bits == 16) s += ((const int16_t *)data)[k] / 32768.f;
                    else if (bits == 24) { const BYTE *p = data + k * 3; uint32_t u = p[0] | (p[1] << 8) | (p[2] << 16); s += (int32_t)(u & 0x800000u ? u | 0xFF000000u : u) / 8388608.f; }
                    else if (bits == 32) s += ((const int32_t *)data)[k] / 2147483648.f;
                }
                mono[i] = s / channels;
            }
            for (float v : mono) if (std::fabs(v) > 1e-5f) { lastSignal = GetTickCount64(); break; }
            cap->ReleaseBuffer(frames);
            if (rs) { conv.clear(); rs->process(mono.data(), mono.size(), conv); q.insert(q.end(), conv.begin(), conv.end()); }
            else q.insert(q.end(), mono.begin(), mono.end());
        }
    }
};

static inline float softLimit(float v) {
    if (!std::isfinite(v)) return 0.f;
    float a = std::fabs(v); return a <= 0.8f ? v : std::copysign(std::min(1.0f, 0.8f + 0.2f * std::tanh((a - 0.8f) / 0.2f)), v);
}

static HRESULT getRenderDevice(IMMDeviceEnumerator *en, const std::wstring &arg, bool explicitDev, Com<IMMDevice> &dev, std::string &err) {
    HRESULT hr = explicitDev ? en->GetDevice(arg.c_str(), &dev) : en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    if (FAILED(hr)) return (err = explicitDev ? "output device not found" : "cannot capture system audio", hr);
    Com<IMMEndpoint> ep; EDataFlow flow = eRender; DWORD state = 0;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&ep))) && SUCCEEDED(ep->GetDataFlow(&flow)) && flow != eRender) return (err = "output device is not a playback device", E_INVALIDARG);
    if (explicitDev && SUCCEEDED(dev->GetState(&state)) && state != DEVICE_STATE_ACTIVE) return (err = "output device is not active (" + deviceName(dev) + ")", AUDCLNT_E_DEVICE_INVALIDATED);
    return S_OK;
}

static int cmdCapture(const std::wstring &micArg, bool useSystem, const std::wstring &outputArg, const std::wstring &appArg) {
    bool useMic = micArg != L"none", explicitOut = !outputArg.empty() && outputArg != L"default";
    if (!useMic && !useSystem) return fail("nothing to capture: microphone and system audio are both off");
    Com<IMMDeviceEnumerator> en; Com<IMMDevice> outputDev; HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)), outputHr = S_OK;
    if (FAILED(hr)) return fail("cannot open audio devices", hr);

    std::string outputDevId, micName, sysName, appJson = "null";
    if (useSystem) {
        std::string outErr;
        if (FAILED(outputHr = getRenderDevice(en, outputArg, explicitOut, outputDev, outErr))) { if (explicitOut) return fail(outErr, outputHr); }
        else outputDevId = deviceId(outputDev);
    }
    DWORD appPid = 0; std::wstring appExe;
    if (!appArg.empty()) { std::string err; if (!(appPid = resolveApp(appArg, outputDevId, appExe, err))) return fail(err); }

    Source mic{"microphone", false}, sys{"system", true};
    if (useMic) {
        Com<IMMDevice> d;
        hr = (micArg.empty() || micArg == L"default") ? en->GetDefaultAudioEndpoint(eCapture, eConsole, &d) : en->GetDevice(micArg.c_str(), &d);
        if (FAILED(hr)) return fail("microphone not found", hr);
        micName = deviceName(d);
        if (FAILED(hr = mic.open(d))) return fail("cannot start the microphone " + micName, hr);
    }
    if (appPid) {
        if (FAILED(hr = sys.openProcess(appPid))) return fail("cannot capture the sound of " + utf8(appExe), hr);
        appJson = JObj().num("pid", appPid).str("exe", appExe).str("name", programName(appPid, appExe)).done();
    } else if (useSystem) {
        hr = outputDev ? (sysName = deviceName(outputDev), sys.open(outputDev)) : outputHr;
        if (FAILED(hr)) {
            if (explicitOut) return fail("cannot capture the output device " + sysName, hr);
            if (!useMic) return fail("cannot capture system audio", hr);
            logj(JObj().str("warning", "system audio unavailable, recording the microphone only").done()); useSystem = false;
        }
    }
    logj(JObj().str("event", "started").raw("microphone", useMic ? jsonEscape(micName) : "null").raw("system", useSystem && !appPid ? jsonEscape(sysName) : "null")
               .raw("app", appJson).raw("microphoneMuted", useMic ? jmuted(mic.muted) : "null").done());

    auto stop = std::make_shared<std::atomic<bool>>(false);
    std::thread([stop] { char line[64]; while (fgets(line, sizeof line, stdin)) if (strncmp(line, "stop", 4) == 0) break; *stop = true; }).detach();

    ULONGLONG start = GetTickCount64(), lastCheck = start;
    HANDLE appProc = appPid ? OpenProcess(SYNCHRONIZE, FALSE, appPid) : nullptr;
    struct CloseH { HANDLE &h; ~CloseH() { if (h) CloseHandle(h); } } appGuard{appProc};
    mic.lastSignal = start; unsigned long long emitted = 0; std::vector<float> out;
    while (!*stop) {
        Sleep(10); ULONGLONG now = GetTickCount64();
        if (now - lastCheck >= 1000) {
            lastCheck = now;
            if (appProc && WaitForSingleObject(appProc, 0) == WAIT_OBJECT_0) { CloseHandle(appProc); appProc = nullptr; logj(JObj().str("event", "app-exited").str("exe", appExe).done()); }
            if (useMic) {
                if (int m = mic.readMuted(); m >= 0 && m != mic.muted) { mic.muted = m; logj(JObj().str("event", "mute").str("source", "microphone").raw("muted", jmuted(m)).done()); }
                if (bool sil = now - mic.lastSignal >= 10000; sil != mic.silent) { mic.silent = sil; logj(JObj().str("event", "silent").str("source", "microphone").flag("silent", sil).done()); }
            }
        }
        if (useMic && !mic.poll()) return fail("the microphone stopped (device removed?)");
        if (useSystem && !sys.poll()) {
            if (appPid) { logj(JObj().str("warning", "the program's sound stopped arriving; recording silence for it").done()); sys.alive = false; }
            else { logj(JObj().str("warning", "system audio stopped, continuing with the microphone").done()); useSystem = false; if (!useMic) return fail("system audio stopped"); }
        }
        out.clear();
        if (useMic) {
            out.resize(mic.q.size());
            for (size_t i = 0; i < out.size(); i++) { float v = mic.q.front(); mic.q.pop_front(); if (useSystem && !sys.q.empty()) { v += sys.q.front(); sys.q.pop_front(); } out[i] = softLimit(v); }
        } else {
            ULONGLONG t = GetTickCount64();
            long long due = (long long)((t - start) * (SR / 1000)) - SR / 10 - (long long)emitted;
            if (due > SR) { due = SR; ULONGLONG expMs = (ULONGLONG)((emitted + (unsigned long long)due + SR / 10) / (SR / 1000)); start = t >= expMs ? t - expMs : 0; }
            for (long long i = 0; i < due; i++) { float v = sys.q.empty() ? 0.f : sys.q.front(); if (!sys.q.empty()) sys.q.pop_front(); out.push_back(softLimit(v)); }
        }
        while (sys.q.size() > (size_t)SR / 2) sys.q.pop_front();
        emitted += out.size(); writeSamples(out.data(), out.size());
    }
    if (mic.alive) mic.client->Stop(); if (sys.alive) sys.client->Stop();
    char b[96]; snprintf(b, sizeof b, "{\"event\":\"stopped\",\"seconds\":%.2f}", emitted / (double)SR);
    return (logj(b), 0);
}

// ---- whisper ----------------------------------------------------------------------------------

static bool readExact(void *dst, size_t n) { for (char *p = (char *)dst; n > 0;) { size_t r = fread(p, 1, n, stdin); if (!r) return false; p += r; n -= r; } return true; }

static int cmdWhisper(const std::wstring &model, const std::string &lang, int threads, int beam, const std::string &prompt, bool useGpu, int gpu, bool verbose) {
    if (!verbose) whisper_log_set([](ggml_log_level, const char *, void *) {}, nullptr);
    ggml_backend_load_all_from_path(utf8(app::parentDir(app::exePath())).c_str());
    FILE *f = _wfopen(model.c_str(), L"rb"); if (!f) return fail("cannot open model " + utf8(model));
    whisper_model_loader loader{f, [](void *c, void *o, size_t n) { return fread(o, 1, n, (FILE *)c); }, [](void *c) { return feof((FILE *)c) != 0; }, [](void *c) { fclose((FILE *)c); }};
    whisper_context_params cp = whisper_context_default_params(); cp.use_gpu = cp.flash_attn = useGpu; cp.gpu_device = gpu;
    whisper_context *ctx = whisper_init_with_params(&loader, cp); if (!ctx) return fail("cannot load model " + utf8(model));
    const char *sysInfo = whisper_print_system_info();
    logj(JObj().str("event", "ready").flag("multilingual", whisper_is_multilingual(ctx)).str("system", sysInfo ? sysInfo : "").done());

    std::vector<float> pcm; char line[256];
    while (fgets(line, sizeof line, stdin)) {
        long long id = 0, offsetMs = 0, n = 0; char reqLang[16] = "";
        if (sscanf(line, "T %lld %lld %lld %15s", &id, &offsetMs, &n, reqLang) < 3 || n < 0) { logj("{\"error\":\"bad request header\"}"); continue; }
        pcm.resize((size_t)n); if (!readExact(pcm.data(), (size_t)n * sizeof(float))) break;
        std::string useLang = reqLang[0] ? reqLang : lang;
        whisper_full_params p = whisper_full_default_params(beam > 1 ? WHISPER_SAMPLING_BEAM_SEARCH : WHISPER_SAMPLING_GREEDY);
        if (beam > 1) p.beam_search.beam_size = beam;
        p.n_threads = threads; p.language = useLang.c_str(); p.translate = false; p.no_context = true;
        p.print_progress = p.print_realtime = p.print_special = p.print_timestamps = false; p.suppress_nst = p.token_timestamps = true;
        if (!prompt.empty()) p.initial_prompt = prompt.c_str();
        if (pcm.size() < (size_t)SR) pcm.resize(SR + SR / 10, 0.f);

        JObj res; res.num("id", id);
        if (whisper_full(ctx, p, pcm.data(), (int)pcm.size()) != 0) res.str("error", "recognition failed");
        else {
            const char *ls = whisper_lang_str(whisper_full_lang_id(ctx)); std::string segs = "[";
            for (int i = 0, ns = whisper_full_n_segments(ctx); i < ns; i++) {
                long long t0 = whisper_full_get_segment_t0(ctx, i) * 10 + offsetMs, t1 = whisper_full_get_segment_t1(ctx, i) * 10 + offsetMs, k0 = -1, k1 = -1;
                for (int j = 0, nt = whisper_full_n_tokens(ctx, i); j < nt; j++) {
                    whisper_token_data td = whisper_full_get_token_data(ctx, i, j);
                    if (td.id >= whisper_token_eot(ctx) || td.t0 < 0 || td.t1 <= td.t0) continue;
                    if (k0 < 0 || td.t0 * 10 + offsetMs < k0) k0 = td.t0 * 10 + offsetMs;
                    if (td.t1 * 10 + offsetMs > k1) k1 = td.t1 * 10 + offsetMs;
                }
                char prob[32]; snprintf(prob, sizeof prob, "%.3f", whisper_full_get_segment_no_speech_prob(ctx, i));
                const char *st = whisper_full_get_segment_text(ctx, i);
                segs += (i ? "," : "") + JObj().num("start", t0).num("end", t1).num("tokStart", k0).num("tokEnd", k1).raw("noSpeech", prob).str("text", st ? st : "").done();
            }
            res.str("lang", ls ? ls : "").raw("segments", segs + "]");
        }
        fprintf(stdout, "%s\n", res.done().c_str()); fflush(stdout);
    }
    return (whisper_free(ctx), 0);
}

// ---- main -------------------------------------------------------------------------------------

int wmain(int argc, wchar_t **argv) {
    _setmode(_fileno(stdout), _O_BINARY); _setmode(_fileno(stdin), _O_BINARY);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (argc < 2) return fail("usage: scriptorium-core devices | apps | documents-dir | decode <file> | capture [...] | whisper --model <file> [...]");
    std::wstring cmd = argv[1];
    auto opt = [&](const wchar_t *k, const std::wstring &def) { for (int i = 2; i + 1 < argc; i++) if (k == std::wstring(argv[i])) return std::wstring(argv[i + 1]); return def; };
    auto flag = [&](const wchar_t *k) { for (int i = 2; i < argc; i++) if (k == std::wstring(argv[i])) return true; return false; };
    if (cmd == L"devices") return cmdDevices();
    if (cmd == L"documents-dir") return cmdDocumentsDir();
    if (cmd == L"decode") return argc < 3 ? fail("decode needs a file") : cmdDecode(argv[2]);
    if (cmd == L"apps") return cmdApps();
    if (cmd == L"capture") {
        std::wstring output = opt(L"--output-device", L""), app = opt(L"--app", L"");
        if ((!output.empty() || !app.empty()) && flag(L"--no-system")) return fail((output.empty() ? std::string("--app") : "--output-device") + " and --no-system cannot be used together");
        return cmdCapture(opt(L"--mic", L"default"), !flag(L"--no-system"), output, app);
    }
    if (cmd == L"whisper") {
        std::wstring model = opt(L"--model", L""); if (model.empty()) return fail("whisper needs --model");
        int defT = (int)std::clamp(std::thread::hardware_concurrency(), 1u, 16u);
        return cmdWhisper(model, utf8(opt(L"--lang", L"auto")), _wtoi(opt(L"--threads", std::to_wstring(defT)).c_str()), _wtoi(opt(L"--beam", L"5").c_str()),
                          utf8(opt(L"--prompt", L"")), !flag(L"--no-gpu"), _wtoi(opt(L"--gpu", L"0").c_str()), flag(L"--verbose"));
    }
    return fail("unknown command");
}
