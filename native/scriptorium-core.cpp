// scriptorium-core.exe: devices, apps, documents-dir, Media Foundation decode, WASAPI capture, persistent ASR.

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
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "transcribe.h"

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
    std::unique_ptr<Resampler> rs;
    std::vector<float> q, mono, conv; size_t qHead = 0;

    size_t qSize() const { return q.size() - qHead; }
    bool qEmpty() const { return qHead >= q.size(); }
    float qPop() { return q[qHead++]; }
    void qCompact() {
        if (qHead == q.size()) { q.clear(); qHead = 0; }
        else if (qHead >= 4096 && qHead * 2 >= q.size()) { q.erase(q.begin(), q.begin() + (ptrdiff_t)qHead); qHead = 0; }
    }
    void qDropTo(size_t maxLen) { if (qSize() > maxLen) { qHead = q.size() - maxLen; qCompact(); } }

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
        Sleep(25); ULONGLONG now = GetTickCount64();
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
            out.resize(mic.qSize());
            for (size_t i = 0; i < out.size(); i++) { float v = mic.qPop(); if (useSystem && !sys.qEmpty()) v += sys.qPop(); out[i] = softLimit(v); }
            mic.qCompact();
        } else {
            ULONGLONG t = GetTickCount64();
            long long due = (long long)((t - start) * (SR / 1000)) - SR / 10 - (long long)emitted;
            if (due > SR) { due = SR; ULONGLONG expMs = (ULONGLONG)((emitted + (unsigned long long)due + SR / 10) / (SR / 1000)); start = t >= expMs ? t - expMs : 0; }
            if (due > 0) {
                out.resize((size_t)due);
                for (long long i = 0; i < due; i++) out[(size_t)i] = softLimit(sys.qEmpty() ? 0.f : sys.qPop());
            }
        }
        sys.qDropTo((size_t)SR / 2); sys.qCompact();
        emitted += out.size(); writeSamples(out.data(), out.size());
    }
    if (mic.alive) mic.client->Stop(); if (sys.alive) sys.client->Stop();
    char b[96]; snprintf(b, sizeof b, "{\"event\":\"stopped\",\"seconds\":%.2f}", emitted / (double)SR);
    return (logj(b), 0);
}

// ---- speech recognition (transcribe.cpp) ------------------------------------------------------

static bool readExact(void *dst, size_t n) { for (char *p = (char *)dst; n > 0;) { size_t r = fread(p, 1, n, stdin); if (!r) return false; p += r; n -= r; } return true; }

static std::string toLowerAscii(std::string s) {
    for (char &c : s) if (c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
    return s;
}

static transcribe_device_t findGpuDevice(int gpu) {
    if (gpu < 0) return nullptr;
    int found = 0;
    for (int i = 0, n = transcribe_device_count(); i < n; i++) {
        transcribe_device_t d = transcribe_device_get(i);
        transcribe_device_info info;
        transcribe_device_info_init(&info);
        if (transcribe_device_get_info(d, &info) != TRANSCRIBE_OK) continue;
        if (info.device_type == TRANSCRIBE_DEVICE_TYPE_GPU || info.device_type == TRANSCRIBE_DEVICE_TYPE_IGPU) {
            if (found == gpu) return d;
            found++;
        }
    }
    return nullptr;
}

static bool endsWithBytes(const std::string &s, const char *suf) {
    size_t n = strlen(suf);
    return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}

static std::string stripTrailingClosers(std::string s) {
    while (!s.empty()) {
        char c = s.back();
        if (c == '"' || c == '\'' || c == ')' || c == ']' || c == ' ') { s.pop_back(); continue; }
        if (endsWithBytes(s, "\xE2\x80\x9D") || endsWithBytes(s, "\xE2\x80\x99") || endsWithBytes(s, "\xE3\x80\x8D") || endsWithBytes(s, "\xE3\x80\x8F") || endsWithBytes(s, "\xEF\xBC\x89")) {
            s.resize(s.size() - 3); continue;
        }
        break;
    }
    return s;
}

static bool endsWithSentencePunct(const std::string &word, int segWords) {
    std::string s = stripTrailingClosers(word);
    if (s.empty()) return false;
    if (s.back() == '?' || s.back() == '!') return true;
    if (endsWithBytes(s, "\xE3\x80\x82") || endsWithBytes(s, "\xEF\xBC\x9F") || endsWithBytes(s, "\xEF\xBC\x81")) return true; // 。？！
    if (s.back() == '.') {
        if (endsWithBytes(s, "...")) return segWords >= 2;
        return segWords >= 2 || s.size() >= 6;
    }
    return false;
}

static bool endsWithClausePunct(const std::string &word) {
    std::string s = stripTrailingClosers(word);
    if (s.empty()) return false;
    if (s.back() == ',' || s.back() == ';') return true;
    return endsWithBytes(s, "\xEF\xBC\x8C") || endsWithBytes(s, "\xE3\x80\x81") || endsWithBytes(s, "\xEF\xBC\x9B"); // ，、；
}

static bool isCjkNoSpace(const std::string &lang, const std::string &sample) {
    if (lang == "zh" || lang == "ja") return true;
    if (lang != "auto" && !lang.empty()) return false;
    size_t cjk = 0, other = 0;
    for (size_t i = 0; i < sample.size(); ) {
        unsigned char b0 = (unsigned char)sample[i];
        uint32_t cp = b0; size_t len = 1;
        if ((b0 & 0xE0) == 0xC0 && i + 1 < sample.size()) { cp = ((b0 & 0x1F) << 6) | ((unsigned char)sample[i + 1] & 0x3F); len = 2; }
        else if ((b0 & 0xF0) == 0xE0 && i + 2 < sample.size()) { cp = ((b0 & 0x0F) << 12) | (((unsigned char)sample[i + 1] & 0x3F) << 6) | ((unsigned char)sample[i + 2] & 0x3F); len = 3; }
        else if ((b0 & 0xF8) == 0xF0 && i + 3 < sample.size()) { cp = ((b0 & 0x07) << 18) | (((unsigned char)sample[i + 1] & 0x3F) << 12) | (((unsigned char)sample[i + 2] & 0x3F) << 6) | ((unsigned char)sample[i + 3] & 0x3F); len = 4; }
        i += len;
        if ((cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF)) cjk++;
        else if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0x00C0 && cp <= 0x024F)) other++;
    }
    return cjk > 0 && cjk > other;
}

struct GroupedSeg { int64_t t0 = 0, t1 = 0; std::string text; };

static std::vector<GroupedSeg> groupWordsToSegments(const transcribe_session *sess, const std::string &lang) {
    int nw = transcribe_n_words(sess);
    std::vector<GroupedSeg> out;
    if (nw <= 0) return out;
    const char *full = transcribe_full_text(sess);
    bool noSpace = isCjkNoSpace(lang, full ? std::string(full) : std::string());

    GroupedSeg cur; int curWords = 0;
    auto flush = [&] {
        if (!cur.text.empty()) {
            if (cur.t1 < cur.t0) cur.t1 = cur.t0;
            out.push_back(std::move(cur));
            cur = {};
            curWords = 0;
        }
    };

    for (int i = 0; i < nw; i++) {
        transcribe_word w;
        transcribe_word_init(&w);
        if (transcribe_get_word(sess, i, &w) != TRANSCRIBE_OK || !w.text || !w.text[0]) continue;
        std::string wt = w.text;
        while (!wt.empty() && wt.front() == ' ') wt.erase(wt.begin());
        while (!wt.empty() && wt.back() == ' ') wt.pop_back();
        if (wt.empty()) continue;

        if (curWords > 0) {
            int64_t gap = w.t0_ms - cur.t1;
            int64_t span = cur.t1 - cur.t0;
            if (gap >= 800 || (span >= 10000 && gap >= 350) || span >= 15000) flush();
        }
        if (curWords == 0) {
            cur.t0 = w.t0_ms;
            cur.t1 = std::max(w.t0_ms, w.t1_ms);
            cur.text = wt;
        } else {
            if (!noSpace) cur.text.push_back(' ');
            cur.text += wt;
            if (w.t1_ms > cur.t1) cur.t1 = w.t1_ms;
        }
        curWords++;

        int64_t span = cur.t1 - cur.t0;
        if (endsWithSentencePunct(wt, curWords) || (span >= 10000 && endsWithClausePunct(wt))) flush();
    }
    flush();
    return out;
}

static int cmdTranscribe(const std::wstring &model, const std::string &lang, int threads, const std::string &style, const std::string &prompt, bool useGpu, int gpu, bool verbose) {
    if (!verbose) transcribe_log_set([](transcribe_log_level, const char *, void *) {}, nullptr);

    std::string binDir = utf8(app::parentDir(app::exePath()));
    transcribe_backend_init_params bp;
    transcribe_backend_init_params_init(&bp);
    bp.artifact_dir = binDir.c_str();
    bp.allowed_backends = useGpu ? TRANSCRIBE_BACKEND_MASK_ALL : TRANSCRIBE_BACKEND_MASK_CPU;
    transcribe_status st = transcribe_init_backends_ex(&bp);
    if (st != TRANSCRIBE_OK) return fail(std::string("cannot initialize speech backends (") + transcribe_status_string(st) + ")");

    transcribe_model_load_params lp;
    transcribe_model_load_params_init(&lp);
    lp.no_mmap = false;
    if (!useGpu) {
        lp.backend = TRANSCRIBE_BACKEND_CPU;
    } else {
        lp.backend = TRANSCRIBE_BACKEND_AUTO;
        if (transcribe_device_t dev = findGpuDevice(gpu)) lp.device = dev;
    }

    transcribe_model *m = nullptr;
    std::string modelUtf8 = utf8(model);
    st = transcribe_model_load_file(modelUtf8.c_str(), &lp, &m);
    if (st != TRANSCRIBE_OK || !m) return fail("cannot load model " + modelUtf8 + " (" + transcribe_status_string(st) + ")");
    struct ModelGuard { transcribe_model *p = nullptr; ~ModelGuard() { if (p) transcribe_model_free(p); } } modelGuard{m};

    transcribe_session_params sp;
    transcribe_session_params_init(&sp);
    sp.n_threads = threads;
    transcribe_session *sess = nullptr;
    st = transcribe_session_init(m, &sp, &sess);
    if (st != TRANSCRIBE_OK || !sess) return fail(std::string("cannot initialize speech session (") + transcribe_status_string(st) + ")");
    struct SessGuard { transcribe_session *p = nullptr; ~SessGuard() { if (p) transcribe_session_free(p); } } sessGuard{sess};

    transcribe_capabilities caps;
    transcribe_capabilities_init(&caps);
    transcribe_model_get_capabilities(m, &caps);
    const char *rawBackend = transcribe_model_backend(m);
    std::string backend = toLowerAscii(rawBackend && rawBackend[0] ? rawBackend : "cpu");
    const char *arch = transcribe_model_arch_string(m);
    const char *variant = transcribe_model_variant_string(m);
    std::string sysInfo = rawBackend && rawBackend[0] ? rawBackend : "CPU";
    if (transcribe_device_t dev = transcribe_model_device(m)) {
        transcribe_device_info di;
        transcribe_device_info_init(&di);
        if (transcribe_device_get_info(dev, &di) == TRANSCRIBE_OK && di.description && di.description[0]) {
            sysInfo += std::string(" (") + di.description + ")";
        }
    }
    const bool supportsStyle = transcribe_model_supports(m, TRANSCRIBE_FEATURE_TRANSCRIPT_STYLE);
    const bool supportsPrompt = transcribe_model_supports(m, TRANSCRIBE_FEATURE_CONTEXT_PROMPT);

    logj(JObj().str("event", "ready").flag("multilingual", caps.n_languages > 1 || caps.supports_language_detect)
             .str("backend", backend).str("arch", arch ? arch : "").str("variant", variant ? variant : "").str("system", sysInfo).done());

    std::vector<float> pcm; char line[256];
    while (fgets(line, sizeof line, stdin)) {
        long long id = 0, offsetMs = 0, n = 0; char reqLang[16] = "";
        if (sscanf(line, "T %lld %lld %lld %15s", &id, &offsetMs, &n, reqLang) < 3 || n < 0) { logj("{\"error\":\"bad request header\"}"); continue; }
        pcm.resize((size_t)n); if (n > 0 && !readExact(pcm.data(), (size_t)n * sizeof(float))) break;
        std::string useLang = reqLang[0] ? reqLang : lang;

        JObj res; res.num("id", id);
        if (n == 0) {
            res.str("lang", useLang == "auto" ? "" : useLang).raw("segments", "[]");
            fprintf(stdout, "%s\n", res.done().c_str()); fflush(stdout);
            continue;
        }
        int64_t pcmMs = (int64_t)((double)pcm.size() * 1000.0 / SR);
        if (pcm.size() < (size_t)(SR / 2)) pcm.resize((size_t)(SR / 2), 0.f);

        transcribe_run_params rp;
        transcribe_run_params_init(&rp);
        rp.task = TRANSCRIBE_TASK_TRANSCRIBE;
        rp.timestamps = TRANSCRIBE_TIMESTAMPS_AUTO;
        rp.language = (useLang.empty() || useLang == "auto") ? nullptr : useLang.c_str();
        if (supportsStyle) rp.transcript_style = (style == "clean") ? TRANSCRIBE_TRANSCRIPT_STYLE_CLEAN : TRANSCRIBE_TRANSCRIPT_STYLE_VERBATIM;
        if (!prompt.empty() && supportsPrompt) rp.prompt = prompt.c_str();

        st = transcribe_run(sess, pcm.data(), (int)pcm.size(), &rp);
        if (st != TRANSCRIBE_OK && st != TRANSCRIBE_ERR_OUTPUT_TRUNCATED) {
            res.str("error", std::string("recognition failed (") + transcribe_status_string(st) + ")");
        } else {
            const char *det = transcribe_detected_language(sess);
            std::string outLang = (det && det[0]) ? det : (useLang == "auto" ? "" : useLang);
            std::string segs = "[";
            bool firstSeg = true;
            if (transcribe_returned_timestamp_kind(sess) == TRANSCRIBE_TIMESTAMPS_WORD && transcribe_n_words(sess) > 0) {
                for (const GroupedSeg &g : groupWordsToSegments(sess, outLang.empty() ? useLang : outLang)) {
                    int64_t t0 = g.t0 + offsetMs;
                    int64_t t1 = std::max(g.t1, g.t0 + 160) + offsetMs;
                    segs += (firstSeg ? "" : ",") + JObj().num("start", t0).num("end", t1).num("tokStart", t0).num("tokEnd", t1).raw("noSpeech", "0.000").str("text", g.text).done();
                    firstSeg = false;
                }
            } else {
                for (int i = 0, ns = transcribe_n_segments(sess); i < ns; i++) {
                    transcribe_segment seg;
                    transcribe_segment_init(&seg);
                    if (transcribe_get_segment(sess, i, &seg) != TRANSCRIBE_OK || !seg.text || !seg.text[0]) continue;
                    int64_t t0 = seg.t0_ms + offsetMs;
                    int64_t t1 = (seg.t1_ms > seg.t0_ms ? seg.t1_ms : std::max<int64_t>(seg.t0_ms + 160, pcmMs)) + offsetMs;
                    segs += (firstSeg ? "" : ",") + JObj().num("start", t0).num("end", t1).num("tokStart", t0).num("tokEnd", t1).raw("noSpeech", "0.000").str("text", seg.text).done();
                    firstSeg = false;
                }
            }
            res.str("lang", outLang).raw("segments", segs + "]");
        }
        fprintf(stdout, "%s\n", res.done().c_str()); fflush(stdout);
    }
    return 0;
}

// ---- main -------------------------------------------------------------------------------------

int wmain(int argc, wchar_t **argv) {
    _setmode(_fileno(stdout), _O_BINARY); _setmode(_fileno(stdin), _O_BINARY);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (argc < 2) return fail("usage: scriptorium-core devices | apps | documents-dir | decode <file> | capture [...] | transcribe --model <file> [...]");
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
    if (cmd == L"transcribe" || cmd == L"whisper") {
        std::wstring model = opt(L"--model", L""); if (model.empty()) return fail(utf8(cmd) + " needs --model");
        int defT = (int)std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u);
        return cmdTranscribe(model, utf8(opt(L"--lang", L"auto")), _wtoi(opt(L"--threads", std::to_wstring(defT)).c_str()),
                             utf8(opt(L"--style", L"verbatim")), utf8(opt(L"--prompt", L"")),
                             !flag(L"--no-gpu"), _wtoi(opt(L"--gpu", L"0").c_str()), flag(L"--verbose"));
    }
    return fail("unknown command");
}
