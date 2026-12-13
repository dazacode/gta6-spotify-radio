// Audio engine: see audio.hpp. One worker thread owns every COM object; the game thread only touches atomics and
// two short mutexes (source and status), so it never waits on audio work.
#include "audio.hpp"

#include <windows.h>
#include <process.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <audiopolicy.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "shared.hpp"

namespace sr::audio {
namespace {

using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::FtmBase;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

constexpr DWORD kRate = 48000;
constexpr WORD kChannels = 2;
constexpr UINT32 kFramesPerMs = kRate / 1000;

constexpr std::int64_t kHeartbeatTimeoutMs = 300;
constexpr std::int64_t kScanEveryMs = 1000;
constexpr std::int64_t kVolumeStepMs = 50;            // VolumeOnly: 20 steps a second
constexpr std::int64_t kStatusEveryMs = 250;
constexpr std::int64_t kSilentFallbackMs = 2500;      // muted + playing + silent capture -> VolumeOnly
constexpr std::int64_t kNoAudioMs = 5000;             // no session + playing + silent -> NoAudio
constexpr std::int64_t kPipelineGraceMs = 1500;       // render/capture down this long -> unmute the app
constexpr std::int64_t kRetryMs = 1000;

constexpr UINT32 kRenderFloorFrames = 20 * kFramesPerMs;   // keep at least this much queued in the device
constexpr UINT32 kRingHighFrames = 40 * kFramesPerMs;      // more than this waiting: drop oldest...
constexpr UINT32 kRingTrimFrames = 20 * kFramesPerMs;      // ...down to this
constexpr UINT32 kRingCapFrames = 500 * kFramesPerMs;
constexpr float kDuckVolume = 0.0001f;                   // the app's session volume while we play it (-80 dB)
constexpr float kLoudRms = 3.0e-5f;                       // about -90 dBFS (compensated): anything above is "not silent"
// The session volume applies before the loopback tap (measured: at 1e-4 the float capture is the signal 10000x
// smaller, exact; mute or 0 deliver no packets), so captured samples are multiplied by 1 / the volume set.
constexpr float kPeakMax = 2.0f;                          // a compensated packet louder: the volume is not where we think
constexpr std::int64_t kHoldPlayingMs = 700;              // after lowering a playing app: Windows ramps it, don't feed
constexpr std::int64_t kHoldPausedMs = 150;               // lowered while paused: nothing to ramp
constexpr std::int64_t kGateHoldMs = 300;                 // after a gated packet
constexpr std::int64_t kStallMs = 70;                     // the hook read nothing for this long: we play it
constexpr float kMixRampFrames = 120.0f * kFramesPerMs;   // the crossfade between the game and our output

std::int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

WAVEFORMATEX StreamFormat() {
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wf.nChannels = kChannels;
    wf.nSamplesPerSec = kRate;
    wf.wBitsPerSample = 32;
    wf.nBlockAlign = static_cast<WORD>(kChannels * 4);
    wf.nAvgBytesPerSec = kRate * wf.nBlockAlign;
    return wf;
}

std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring FromUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

bool SameName(const std::wstring& a, const std::wstring& b) {
    if (a.empty() || b.empty()) return false;
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()),
                                TRUE) == CSTR_EQUAL;
}

std::wstring ExeNameOfPid(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t path[MAX_PATH * 2] = L"";
    DWORD len = static_cast<DWORD>(std::size(path));
    BOOL ok = QueryFullProcessImageNameW(h, 0, path, &len);
    CloseHandle(h);
    if (!ok) return {};
    std::wstring p(path, len);
    size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? p : p.substr(slash + 1);
}

bool ProcessExists(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD code = 0;
    BOOL ok = GetExitCodeProcess(h, &code);
    CloseHandle(h);
    return ok && code == STILL_ACTIVE;
}

// ---------------------------------------------------------------------------------------------------------------
// State shared with the game thread.

struct RunCtx {
    HANDLE stop = nullptr;
    Options opts;
};

struct Global {
    std::mutex ctl;                         // Start / Stop
    HANDLE thread = nullptr;
    RunCtx* run = nullptr;
    std::atomic<HANDLE> wake{nullptr};      // auto-reset; created once, never closed
    std::atomic<bool> deviceChanged{false};

    std::mutex srcMu;
    std::uint32_t pid = 0;
    std::wstring exe;
    std::uint64_t srcGen = 0;
    std::atomic<bool> playing{false};

    std::atomic<float> gain{0.0f}, outside{0.0f}, carTone{0.7f};
    std::atomic<bool> gameSink{false};
    std::atomic<float> directTarget{0.0f}, directNow{1.0f};
    std::atomic<std::int64_t> lastHeartbeat{0};
    std::atomic<int> mode{static_cast<int>(Mode::Idle)};

    std::mutex statusMu;
    std::string status = "audio: stopped";
};

Global g;

void Wake() {
    if (HANDLE h = g.wake.load()) SetEvent(h);
}

void SetStatus(std::string s) {
    std::lock_guard<std::mutex> lock(g.statusMu);
    g.status = std::move(s);
}

// ---------------------------------------------------------------------------------------------------------------
// COM helpers.

class ActivateHandler
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, FtmBase, IActivateAudioInterfaceCompletionHandler> {
public:
    ActivateHandler() { done = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    ~ActivateHandler() {
        if (done) CloseHandle(done);
    }
    STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation* op) override {
        HRESULT activateHr = E_FAIL;
        ComPtr<IUnknown> unk;
        HRESULT hr = op ? op->GetActivateResult(&activateHr, &unk) : E_POINTER;
        if (SUCCEEDED(hr)) hr = activateHr;
        if (SUCCEEDED(hr)) hr = unk ? unk.As(&client) : E_NOINTERFACE;
        result = hr;
        SetEvent(done);
        return S_OK;
    }
    HANDLE done = nullptr;
    HRESULT result = E_PENDING;
    ComPtr<IAudioClient> client;
};

class DeviceNotify : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMMNotificationClient> {
public:
    STDMETHOD(OnDeviceStateChanged)(LPCWSTR, DWORD) override { return S_OK; }
    STDMETHOD(OnDeviceAdded)(LPCWSTR) override { return S_OK; }
    STDMETHOD(OnDeviceRemoved)(LPCWSTR) override { return S_OK; }
    STDMETHOD(OnDefaultDeviceChanged)(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) {
            g.deviceChanged = true;
            Wake();
        }
        return S_OK;
    }
    STDMETHOD(OnPropertyValueChanged)(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};

// ---------------------------------------------------------------------------------------------------------------
// The worker: everything below runs on the audio thread only.

struct SavedSession {
    std::wstring inst;      // IAudioSessionControl2::GetSessionInstanceIdentifier
    std::wstring exe;
    float volume = 1.0f;
    bool mute = false;
    bool pending = false;   // to be put back (by id, else by exe name) as soon as a matching session is seen
};

struct LiveSession {
    ComPtr<ISimpleAudioVolume> vol;
    std::wstring inst, exe;
    bool taken = false;
};

struct Held {
    ComPtr<ISimpleAudioVolume> vol;
    float original = 1.0f;
    float last = -1.0f;
};

class Worker {
public:
    Worker(const Options& o, HANDLE stop) : opts_(o), stop_(stop) {}
    void Run();

private:
    // sessions
    std::vector<LiveSession> Enumerate();
    void Scan(bool wantMute, bool wantVolume);
    void RestoreAll();
    void Persist();
    void LoadRestoreFile();
    void ApplyVolumes(std::int64_t now);

    // pipeline
    HRESULT OpenCapture(DWORD pid);
    HRESULT OpenRender();
    void CloseCapture();
    void CloseRender();
    void PumpCapture(std::int64_t now);
    void PumpRender();
    void RingPush(const float* src, UINT32 frames);
    void RingPop(float* dst, UINT32 frames);
    void RingDrop(UINT32 frames);
    void SinkPush(const float* src, UINT32 frames);
    void SetFeeding(bool on);

    void Tick(std::int64_t now);
    void UpdateStatus(std::int64_t now);

    Options opts_;
    HANDLE stop_;
    HANDLE capEvent_ = nullptr, renEvent_ = nullptr;
    ComPtr<IMMDeviceEnumerator> enumerator_;
    ComPtr<DeviceNotify> notify_;
    bool notifyRegistered_ = false;

    // source
    std::uint64_t srcGen_ = ~0ull;
    std::uint32_t pid_ = 0;
    std::wstring exe_;
    bool playing_ = false;

    Mode base_ = Mode::Idle;     // Idle / Processing / VolumeOnly
    bool noAudio_ = false;       // overlay: shown as Mode::NoAudio
    int prevSessions_ = 0;       // app sessions at the last scan: a first one makes the capture reopen
    bool silenceRetried_ = false;  // reopened the capture once before giving up on a silent one
    bool volumeLatch_ = false;   // fell back for the rest of this run
    std::string latchReason_;

    // capture
    ComPtr<IAudioClient> capClient_;
    ComPtr<IAudioCaptureClient> capture_;
    DWORD capPid_ = 0;
    std::int64_t capRetryAt_ = 0;

    // render
    ComPtr<IAudioClient> renClient_;
    ComPtr<IAudioRenderClient> render_;
    UINT32 renBufferFrames_ = 0;
    UINT32 lastPadding_ = 0;
    std::int64_t renRetryAt_ = 0;
    std::string renError_;

    std::int64_t pipelineDownSince_ = 0;
    bool pipelineWasUp_ = false;

    // compensation and the game sink
    ipc::GameRing* sinkRing_ = nullptr;   // shared memory (opts_.gameRing)
    bool sink_ = false;                   // the sound goes to the game, not to our output
    bool feeding_ = false;                // ring_->feeding as last written
    float mix_ = 1.0f, mixTarget_ = 1.0f; // our own output's share (game sink mode: the rest is the hook's)
    std::uint32_t lastRead_ = 0;          // the hook's read counter, last seen
    std::int64_t readMovedAt_ = 0;        // when it last moved
    bool stalled_ = false;
    float comp_ = 1.0f;                   // capture gain: 1 / the lowered volume while lowered, else 1
    float loweredTo_ = 1.0f;              // the highest session volume read back after lowering
    std::int64_t holdUntil_ = 0;          // no feeding before (the volume ramp after lowering, the peak gate)
    std::uint64_t gated_ = 0;
    std::vector<float> scratch_;          // one compensated packet

    // ring (interleaved stereo frames)
    std::vector<float> ring_;
    size_t ringRead_ = 0, ringCount_ = 0;

    dsp::CarRadio radio_;
    float hbFade_ = 0.0f;   // heartbeat fade 0..1, ramps

    // sessions
    std::vector<SavedSession> saved_;
    std::vector<Held> held_;
    int sessionsFound_ = 0, mutedCount_ = 0;
    std::int64_t nextScan_ = 0, nextVolume_ = 0, nextStatus_ = 0;
    float volCur_ = 1.0f;
    bool fileError_ = false;

    // detection timers ("since" values are reset to now while the condition is false)
    std::int64_t playingSince_ = 0, mutedSince_ = 0, noSessionSince_ = 0, lastLoud_ = 0;
    double rmsPow_ = 0.0;
};

// ---- sessions -------------------------------------------------------------------------------------------------

std::vector<LiveSession> Worker::Enumerate() {
    std::vector<LiveSession> out;
    ComPtr<IMMDeviceCollection> devices;
    if (!enumerator_ || FAILED(enumerator_->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices))) return out;
    UINT count = 0;
    devices->GetCount(&count);
    const DWORD self = GetCurrentProcessId();
    std::vector<std::pair<DWORD, std::wstring>> names;
    for (UINT d = 0; d < count; ++d) {
        ComPtr<IMMDevice> dev;
        if (FAILED(devices->Item(d, &dev))) continue;
        ComPtr<IAudioSessionManager2> mgr;
        if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(mgr.GetAddressOf()))))
            continue;
        ComPtr<IAudioSessionEnumerator> sessions;
        if (FAILED(mgr->GetSessionEnumerator(&sessions))) continue;
        int n = 0;
        sessions->GetCount(&n);
        for (int i = 0; i < n; ++i) {
            ComPtr<IAudioSessionControl> ctl;
            if (FAILED(sessions->GetSession(i, &ctl))) continue;
            ComPtr<IAudioSessionControl2> ctl2;
            if (FAILED(ctl.As(&ctl2))) continue;
            DWORD pid = 0;
            if (FAILED(ctl2->GetProcessId(&pid)) || pid == 0 || pid == self) continue;
            std::wstring exe;
            auto it = std::find_if(names.begin(), names.end(), [pid](const auto& p) { return p.first == pid; });
            if (it != names.end()) {
                exe = it->second;
            } else {
                exe = ExeNameOfPid(pid);
                names.emplace_back(pid, exe);
            }
            if (exe.empty()) continue;
            LPWSTR inst = nullptr;
            if (FAILED(ctl2->GetSessionInstanceIdentifier(&inst)) || !inst) continue;
            LiveSession s;
            s.inst = inst;
            CoTaskMemFree(inst);
            s.exe = std::move(exe);
            if (FAILED(ctl.As(&s.vol))) continue;
            out.push_back(std::move(s));
        }
    }
    return out;
}

// Puts back pending sessions, then (wantMute / wantVolume) takes hold of the source app's sessions, recording
// their original state to the restore file before changing anything.
void Worker::Scan(bool wantMute, bool wantVolume) {
    std::vector<LiveSession> live = Enumerate();
    bool dirty = false;

    auto heldById = [&](const std::wstring& inst) {
        return std::any_of(saved_.begin(), saved_.end(),
                           [&](const SavedSession& s) { return s.inst == inst; });
    };

    // Pending restores: by instance id first, then by exe name for sessions nobody else claims.
    for (auto& s : saved_) {
        if (!s.pending) continue;
        for (auto& l : live) {
            if (!l.taken && l.inst == s.inst) {
                l.vol->SetMasterVolume(s.volume, nullptr);
                l.vol->SetMute(s.mute ? TRUE : FALSE, nullptr);
                l.taken = true;
                s.inst.clear();   // done
                break;
            }
        }
    }
    for (auto& s : saved_) {
        if (!s.pending || s.inst.empty()) continue;
        for (auto& l : live) {
            if (!l.taken && SameName(l.exe, s.exe) && !heldById(l.inst)) {
                l.vol->SetMasterVolume(s.volume, nullptr);
                l.vol->SetMute(s.mute ? TRUE : FALSE, nullptr);
                l.taken = true;
                s.inst.clear();
                break;
            }
        }
    }
    const size_t before = saved_.size();
    saved_.erase(std::remove_if(saved_.begin(), saved_.end(),
                                [](const SavedSession& s) { return s.pending && s.inst.empty(); }),
                 saved_.end());
    if (saved_.size() != before) dirty = true;
    if (dirty) Persist();

    // The source app's sessions.
    std::vector<Held> held;
    int found = 0, muted = 0;
    bool changed = false;
    float highest = 0.0f;
    for (auto& l : live) {
        if (!SameName(l.exe, exe_)) continue;
        ++found;
        if (!wantMute && !wantVolume) continue;
        auto rec = std::find_if(saved_.begin(), saved_.end(),
                                [&](const SavedSession& s) { return !s.pending && s.inst == l.inst; });
        if (rec == saved_.end()) {
            float v = 1.0f;
            BOOL m = FALSE;
            if (FAILED(l.vol->GetMasterVolume(&v)) || FAILED(l.vol->GetMute(&m))) continue;
            SavedSession s;
            s.inst = l.inst;
            s.exe = l.exe;
            s.volume = v;
            s.mute = m != FALSE;
            saved_.push_back(std::move(s));
            Persist();   // on disk before the first change
            rec = saved_.end() - 1;
        }
        if (wantMute) {
            // Not SetMute: a session mute (or volume 0) silences process loopback. The session volume applies before
            // the tap too, but in float -80 dB keeps the signal exact: the app is turned down to inaudible and the
            // capture is multiplied back up (comp_). A muted app is unmuted while we play it. (The originals were
            // saved above and come back on restore.)
            float v = 1.0f;
            BOOL m = FALSE;
            if (SUCCEEDED(l.vol->GetMasterVolume(&v)) && v > kDuckVolume * 1.5f &&
                SUCCEEDED(l.vol->SetMasterVolume(kDuckVolume, nullptr)))
                changed = true;
            if (SUCCEEDED(l.vol->GetMute(&m)) && m && SUCCEEDED(l.vol->SetMute(FALSE, nullptr))) changed = true;
            if (SUCCEEDED(l.vol->GetMasterVolume(&v))) highest = std::max(highest, v);
            ++muted;
        }
        if (wantVolume) {
            Held h;
            h.vol = l.vol;
            h.original = rec->volume;
            for (const auto& old : held_)
                if (old.vol.Get() == l.vol.Get()) h.last = old.last;
            held.push_back(std::move(h));
        }
    }
    held_ = std::move(held);
    sessionsFound_ = found;
    mutedCount_ = muted;
    if (muted > 0) {
        // the volume actually set (read back); several sessions: the loudest, so the result is never too loud
        if (highest > 0.0f) {
            loweredTo_ = highest;
            comp_ = 1.0f / std::max(highest, kDuckVolume);
        }
        if (changed) {
            const std::int64_t hold = NowMs() + (playing_ ? kHoldPlayingMs : kHoldPausedMs);
            holdUntil_ = std::max(holdUntil_, hold);
        }
    } else {
        comp_ = loweredTo_ = 1.0f;
    }
}

void Worker::RestoreAll() {
    held_.clear();
    mutedCount_ = 0;
    comp_ = loweredTo_ = 1.0f;
    SetFeeding(false);
    if (saved_.empty()) return;
    for (auto& s : saved_) s.pending = true;
    Scan(false, false);
}

void Worker::Persist() {
    const std::wstring& path = opts_.restoreFile;
    if (path.empty()) return;
    if (saved_.empty()) {
        if (!DeleteFileW(path.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) fileError_ = true;
        return;
    }
    // parent folders
    for (size_t i = 1; i < path.size(); ++i) {
        if ((path[i] == L'\\' || path[i] == L'/') && path[i - 1] != L':' && path[i - 1] != L'\\')
            CreateDirectoryW(path.substr(0, i).c_str(), nullptr);
    }
    std::string text = "sr-audio-restore 1\n";
    for (const auto& s : saved_) {
        char num[64];
        std::snprintf(num, sizeof num, "\t%.6f\t%d\n", static_cast<double>(s.volume), s.mute ? 1 : 0);
        text += ToUtf8(s.inst) + "\t" + ToUtf8(s.exe) + num;
    }
    const std::wstring tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        fileError_ = true;
        return;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) &&
              written == text.size();
    ok = ok && FlushFileBuffers(f);
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        fileError_ = true;
        return;
    }
    fileError_ = false;
}

void Worker::LoadRestoreFile() {
    const std::wstring& path = opts_.restoreFile;
    if (path.empty()) return;
    DeleteFileW((path + L".tmp").c_str());
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size{};
    std::string text;
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (1 << 20)) {
        text.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        if (!ReadFile(f, text.data(), static_cast<DWORD>(text.size()), &got, nullptr)) got = 0;
        text.resize(got);
    }
    CloseHandle(f);
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> parts;
        size_t p = 0;
        for (;;) {
            size_t t = line.find('\t', p);
            parts.push_back(line.substr(p, t == std::string::npos ? std::string::npos : t - p));
            if (t == std::string::npos) break;
            p = t + 1;
        }
        if (parts.size() != 4 || parts[0].empty() || parts[1].empty()) continue;
        SavedSession s;
        s.inst = FromUtf8(parts[0]);
        s.exe = FromUtf8(parts[1]);
        s.volume = std::clamp(std::strtof(parts[2].c_str(), nullptr), 0.0f, 1.0f);
        s.mute = parts[3] == "1";
        s.pending = true;
        saved_.push_back(std::move(s));
    }
    if (saved_.empty()) DeleteFileW(path.c_str());   // unreadable or empty: nothing to put back
}

void Worker::ApplyVolumes(std::int64_t now) {
    const bool alive = now - g.lastHeartbeat.load(std::memory_order_relaxed) < kHeartbeatTimeoutMs;
    float want = g.gain.load(std::memory_order_relaxed) * (alive ? 1.0f : 0.0f) *
                 (1.0f - 0.5f * std::clamp(g.outside.load(std::memory_order_relaxed), 0.0f, 1.0f));
    want = std::clamp(want, 0.0f, 1.0f);
    volCur_ += (want - volCur_) * 0.3f;
    if (std::fabs(want - volCur_) < 0.002f) volCur_ = want;
    for (auto& h : held_) {
        const float v = std::clamp(h.original * volCur_, 0.0f, 1.0f);
        if (h.last < 0.0f || std::fabs(v - h.last) > 0.001f) {
            if (SUCCEEDED(h.vol->SetMasterVolume(v, nullptr))) h.last = v;
        }
    }
}

// ---- pipeline -------------------------------------------------------------------------------------------------

HRESULT Worker::OpenCapture(DWORD pid) {
    CloseCapture();
    AUDIOCLIENT_ACTIVATION_PARAMS ap{};
    ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    ap.ProcessLoopbackParams.TargetProcessId = pid;
    ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT pv{};
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(ap);
    pv.blob.pBlobData = reinterpret_cast<BYTE*>(&ap);

    ComPtr<ActivateHandler> handler = Make<ActivateHandler>();
    if (!handler || !handler->done) return E_OUTOFMEMORY;
    ComPtr<IActivateAudioInterfaceAsyncOperation> op;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv,
                                             handler.Get(), &op);
    if (FAILED(hr)) return hr;
    HANDLE waits[2] = {handler->done, stop_};
    DWORD w = WaitForMultipleObjects(2, waits, FALSE, 3000);
    if (w == WAIT_OBJECT_0 + 1) return E_ABORT;
    if (w != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if (FAILED(handler->result)) return handler->result;

    WAVEFORMATEX wf = StreamFormat();
    ComPtr<IAudioClient> client = handler->client;
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                            200000, 0, &wf, nullptr);
    if (FAILED(hr)) return hr;
    if (FAILED(hr = client->SetEventHandle(capEvent_))) return hr;
    ComPtr<IAudioCaptureClient> cap;
    if (FAILED(hr = client->GetService(IID_PPV_ARGS(&cap)))) return hr;
    if (FAILED(hr = client->Start())) return hr;
    capClient_ = client;
    capture_ = cap;
    capPid_ = pid;
    return S_OK;
}

HRESULT Worker::OpenRender() {
    CloseRender();
    if (!enumerator_) return E_POINTER;
    ComPtr<IMMDevice> dev;
    HRESULT hr = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    if (FAILED(hr)) return hr;
    ComPtr<IAudioClient> client;
    hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
    if (FAILED(hr)) return hr;
    WAVEFORMATEX wf = StreamFormat();
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY |
                                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                            300000, 0, &wf, nullptr);
    if (FAILED(hr)) return hr;
    UINT32 frames = 0;
    if (FAILED(hr = client->GetBufferSize(&frames)) || frames == 0) return FAILED(hr) ? hr : E_UNEXPECTED;
    if (FAILED(hr = client->SetEventHandle(renEvent_))) return hr;
    ComPtr<IAudioRenderClient> rc;
    if (FAILED(hr = client->GetService(IID_PPV_ARGS(&rc)))) return hr;
    // start with a little silence so the first packets do not underrun
    BYTE* data = nullptr;
    const UINT32 pre = std::min(frames, kRenderFloorFrames);
    if (SUCCEEDED(rc->GetBuffer(pre, &data))) rc->ReleaseBuffer(pre, AUDCLNT_BUFFERFLAGS_SILENT);
    if (FAILED(hr = client->Start())) return hr;
    renClient_ = client;
    render_ = rc;
    renBufferFrames_ = frames;
    lastPadding_ = pre;
    return S_OK;
}

void Worker::CloseCapture() {
    if (capClient_) capClient_->Stop();
    capture_.Reset();
    capClient_.Reset();
    capPid_ = 0;
    ringRead_ = ringCount_ = 0;
}

void Worker::CloseRender() {
    if (renClient_) renClient_->Stop();
    render_.Reset();
    renClient_.Reset();
    renBufferFrames_ = 0;
    lastPadding_ = 0;
}

void Worker::RingPush(const float* src, UINT32 frames) {
    const size_t cap = ring_.size() / kChannels;
    if (cap == 0) return;
    if (frames > cap) {
        if (src) src += static_cast<size_t>(frames - cap) * kChannels;
        frames = static_cast<UINT32>(cap);
    }
    if (ringCount_ + frames > cap) RingDrop(static_cast<UINT32>(ringCount_ + frames - cap));
    size_t w = (ringRead_ + ringCount_) % cap;
    for (UINT32 i = 0; i < frames; ++i) {
        ring_[w * 2] = src ? src[i * 2] : 0.0f;
        ring_[w * 2 + 1] = src ? src[i * 2 + 1] : 0.0f;
        w = (w + 1) % cap;
    }
    ringCount_ += frames;
    if (ringCount_ > kRingHighFrames) RingDrop(static_cast<UINT32>(ringCount_ - kRingTrimFrames));
}

void Worker::RingPop(float* dst, UINT32 frames) {
    const size_t cap = ring_.size() / kChannels;
    for (UINT32 i = 0; i < frames; ++i) {
        dst[i * 2] = ring_[ringRead_ * 2];
        dst[i * 2 + 1] = ring_[ringRead_ * 2 + 1];
        ringRead_ = (ringRead_ + 1) % cap;
    }
    ringCount_ -= frames;
}

void Worker::RingDrop(UINT32 frames) {
    const size_t cap = ring_.size() / kChannels;
    frames = static_cast<UINT32>(std::min<size_t>(frames, ringCount_));
    ringRead_ = (ringRead_ + frames) % cap;
    ringCount_ -= frames;
}

void Worker::PumpCapture(std::int64_t now) {
    if (!capture_) return;
    for (int guard = 0; guard < 64; ++guard) {
        UINT32 next = 0;
        HRESULT hr = capture_->GetNextPacketSize(&next);
        if (FAILED(hr)) {
            CloseCapture();
            capRetryAt_ = now + kRetryMs;
            return;
        }
        if (next == 0) return;
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        hr = capture_->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
        if (FAILED(hr)) {
            CloseCapture();
            capRetryAt_ = now + kRetryMs;
            return;
        }
        if (hr == AUDCLNT_S_BUFFER_EMPTY || frames == 0) return;
        const float* raw = (flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data ? nullptr : reinterpret_cast<float*>(data);
        const float* f = nullptr;
        double energy = 0.0;
        float peak = 0.0f;
        if (raw) {
            const size_t n = static_cast<size_t>(frames) * kChannels;
            if (scratch_.size() < n) scratch_.resize(n);
            const float c = comp_;
            for (size_t i = 0; i < n; ++i) {
                const float x = std::isfinite(raw[i]) ? raw[i] * c : 0.0f;
                scratch_[i] = x;
                energy += static_cast<double>(x) * x;
                peak = std::max(peak, std::fabs(x));
            }
            f = scratch_.data();
        }
        capture_->ReleaseBuffer(frames);
        if (peak > kPeakMax) {
            // the volume is ramping, or someone raised the app: this would be painfully loud. Drop it, wait a bit,
            // and lower it again at once if it was raised.
            ++gated_;
            holdUntil_ = std::max(holdUntil_, now + kGateHoldMs);
            nextScan_ = std::min(nextScan_, now);
            continue;
        }
        const double meanSq = energy / (static_cast<double>(frames) * kChannels);
        rmsPow_ = rmsPow_ * 0.9 + meanSq * 0.1;
        if (std::sqrt(meanSq) > kLoudRms) lastLoud_ = now;
        if (now < holdUntil_) continue;   // the volume ramp after lowering: not fed anywhere
        if (sink_) {
            if (feeding_) {
                SinkPush(f, frames);
                RingPush(f, frames);   // our own output, at mix_ (silent while the game plays it)
            }
        } else {
            RingPush(f, frames);
        }
    }
}

void Worker::SinkPush(const float* src, UINT32 frames) {
    if (!sinkRing_) return;
    // the only writer: our own counter back from shared memory (also across a restart of the helper)
    const auto w = static_cast<std::uint32_t>(ReadNoFence(&sinkRing_->write));
    constexpr std::uint32_t mask = ipc::kRingFrames - 1;
    for (UINT32 i = 0; i < frames; ++i) {
        const std::uint32_t at = ((w + i) & mask) * 2;
        sinkRing_->data[at] = src ? src[i * 2] : 0.0f;
        sinkRing_->data[at + 1] = src ? src[i * 2 + 1] : 0.0f;
    }
    WriteRelease(&sinkRing_->write, static_cast<LONG>(w + frames));
}

void Worker::SetFeeding(bool on) {
    feeding_ = on;
    if (!sinkRing_) return;
    sinkRing_->comp = comp_;
    sinkRing_->gated = static_cast<LONG>(gated_);
    if ((ReadAcquire(&sinkRing_->feeding) != 0) != on) WriteRelease(&sinkRing_->feeding, on ? 1 : 0);
}

void Worker::PumpRender() {
    if (!render_) return;
    UINT32 padding = 0;
    HRESULT hr = renClient_->GetCurrentPadding(&padding);
    if (FAILED(hr)) {
        renError_ = hr == AUDCLNT_E_DEVICE_INVALIDATED ? "output device changed" : "output device error";
        CloseRender();
        renRetryAt_ = 0;   // reopen at once (on the new default)
        return;
    }
    const UINT32 space = renBufferFrames_ > padding ? renBufferFrames_ - padding : 0;
    const UINT32 take = static_cast<UINT32>(std::min<size_t>(space, ringCount_));
    UINT32 total = take;
    if (padding + take < kRenderFloorFrames) total = std::min(space, kRenderFloorFrames - padding);   // underrun
    lastPadding_ = padding + total;
    if (total == 0) return;
    BYTE* data = nullptr;
    hr = render_->GetBuffer(total, &data);
    if (FAILED(hr) || !data) {
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
            renError_ = "output device changed";
            CloseRender();
            renRetryAt_ = 0;
        }
        return;
    }
    float* out = reinterpret_cast<float*>(data);
    RingPop(out, take);
    std::fill(out + static_cast<size_t>(take) * kChannels, out + static_cast<size_t>(total) * kChannels, 0.0f);
    dsp::Params p;
    p.gain = std::clamp(g.gain.load(std::memory_order_relaxed), 0.0f, 1.0f) * hbFade_;
    p.outside = g.outside.load(std::memory_order_relaxed);
    p.carTone = g.carTone.load(std::memory_order_relaxed);
    radio_.SetTarget(p);
    radio_.Process(out, total);
    // the crossfade with the game: linear, the two carry the same music
    const float step = 1.0f / kMixRampFrames;
    for (UINT32 i = 0; i < total; ++i) {
        if (mix_ < mixTarget_) mix_ = std::min(mixTarget_, mix_ + step);
        else if (mix_ > mixTarget_) mix_ = std::max(mixTarget_, mix_ - step);
        out[i * 2] *= mix_;
        out[i * 2 + 1] *= mix_;
    }
    g.directNow.store(mix_, std::memory_order_relaxed);
    render_->ReleaseBuffer(total, 0);
}

// ---- main loop ------------------------------------------------------------------------------------------------

void Worker::Tick(std::int64_t now) {
    // source (copied under the lock, acted on after it so SetSource never waits on COM work)
    bool srcChanged = false;
    std::uint32_t newPid = 0;
    std::wstring newExe;
    {
        std::lock_guard<std::mutex> lock(g.srcMu);
        if (g.srcGen != srcGen_) {
            srcGen_ = g.srcGen;
            newPid = g.pid;
            newExe = g.exe;
            srcChanged = true;
        }
    }
    if (srcChanged) {
        if (!exe_.empty() && !SameName(newExe, exe_)) {
            RestoreAll();
            noAudio_ = false;
        }
        if (newPid != pid_) {
            CloseCapture();
            capRetryAt_ = 0;
            lastLoud_ = now;
            noAudio_ = false;
        }
        pid_ = newPid;
        exe_ = std::move(newExe);
        nextScan_ = now;
    }
    playing_ = g.playing.load();
    if (!playing_) playingSince_ = now;

    // heartbeat: no ticks for 300 ms -> gain target 0; the DSP's glide makes it a fade
    const bool alive = now - g.lastHeartbeat.load(std::memory_order_relaxed) < kHeartbeatTimeoutMs;
    hbFade_ = alive ? 1.0f : 0.0f;

    // the game sink: the plugin's hook plays the sound, we only capture
    const bool sink = sinkRing_ && g.gameSink.load(std::memory_order_relaxed);
    if (sink != sink_) {
        sink_ = sink;
        SetFeeding(false);
        ringRead_ = ringCount_ = 0;
        renRetryAt_ = 0;   // our own output stays open in both: it covers the game's gaps
        readMovedAt_ = now;
    }

    // mode (the game sink processes even with processing off in the settings: no DSP of ours runs then)
    Mode base = Mode::Idle;
    if (pid_ != 0 && !exe_.empty())
        base = (volumeLatch_ || (!opts_.processAudio && !sink_)) ? Mode::VolumeOnly : Mode::Processing;
    if (base != base_) {
        RestoreAll();
        if (base != Mode::Processing) {
            CloseCapture();
            CloseRender();
        }
        base_ = base;
        noAudio_ = false;
        volCur_ = 1.0f;
        nextScan_ = now;
        lastLoud_ = mutedSince_ = noSessionSince_ = now;
        pipelineWasUp_ = false;
        pipelineDownSince_ = now;
    }

    if (base_ == Mode::Processing) {
        if (g.deviceChanged.exchange(false)) {
            CloseRender();
            renRetryAt_ = 0;
        }
        if (!capture_ && now >= capRetryAt_) {
            HRESULT hr = OpenCapture(pid_);
            if (hr == E_ABORT) return;
            if (FAILED(hr)) {
                CloseCapture();
                if (ProcessExists(pid_)) {
                    // process loopback is missing (Windows before 10 2004) or refused: play as is
                    volumeLatch_ = true;
                    char buf[96];
                    std::snprintf(buf, sizeof buf, "process loopback unavailable, 0x%08lX",
                                  static_cast<unsigned long>(hr));
                    latchReason_ = buf;
                    return;   // next tick switches mode
                }
                capRetryAt_ = now + 2 * kRetryMs;
            } else {
                lastLoud_ = now;
            }
        }
        if (!render_ && now >= renRetryAt_) {
            HRESULT hr = OpenRender();
            if (FAILED(hr)) {
                CloseRender();
                char buf[96];
                std::snprintf(buf, sizeof buf, "no output device (0x%08lX)", static_cast<unsigned long>(hr));
                renError_ = buf;
                renRetryAt_ = now + kRetryMs;
            } else {
                renError_.clear();
            }
        }
        PumpCapture(now);
        PumpRender();

        const bool up = capture_ && (sink_ || render_);
        if (up && !pipelineWasUp_) nextScan_ = now;   // mute right away
        if (up) pipelineDownSince_ = now;
        pipelineWasUp_ = up;
        if (!up && mutedCount_ > 0 && now - pipelineDownSince_ > kPipelineGraceMs) RestoreAll();

        if (now >= nextScan_) {
            nextScan_ = now + kScanEveryMs;
            Scan(up, false);
            // A capture opened before the app had any sound stream may not pick up the stream it opens later:
            // start the capture again when the app's first session shows up.
            if (sessionsFound_ > 0 && prevSessions_ == 0 && capture_) {
                CloseCapture();
                capRetryAt_ = now;
                lastLoud_ = now;
            }
            prevSessions_ = sessionsFound_;
        }
        SetFeeding(sink_ && up && mutedCount_ > 0 && now >= holdUntil_);
        // Seamless: the hook stops reading (the game paused, loading, a hitch): our output takes over at once and
        // hands back when it reads again. The plugin can ask for it too (directTarget).
        if (sink_ && feeding_) {
            const auto r = static_cast<std::uint32_t>(ReadAcquire(&sinkRing_->read));
            if (r != lastRead_) {
                lastRead_ = r;
                readMovedAt_ = now;
            }
            stalled_ = now - readMovedAt_ > kStallMs;
        } else {
            readMovedAt_ = now;
            stalled_ = false;
        }
        // directTarget < 0: no taking over (the player's radio is elsewhere: the game rightly plays none of it)
        const float want = g.directTarget.load(std::memory_order_relaxed);
        mixTarget_ = !sink_ ? 1.0f : want < 0.0f ? 0.0f : stalled_ ? 1.0f : std::min(want, 1.0f);
    } else if (base_ == Mode::VolumeOnly) {
        g.deviceChanged = false;
        if (now >= nextScan_) {
            nextScan_ = now + kScanEveryMs;
            Scan(false, true);
        }
        if (now >= nextVolume_) {
            nextVolume_ = now + kVolumeStepMs;
            ApplyVolumes(now);
        }
    } else {
        g.deviceChanged = false;
        // Idle: only finish pending restores (crash recovery, sessions that came back)
        if (now >= nextScan_) {
            nextScan_ = now + kScanEveryMs;
            if (std::any_of(saved_.begin(), saved_.end(), [](const SavedSession& s) { return s.pending; }))
                Scan(false, false);
            sessionsFound_ = mutedCount_ = 0;
        }
    }

    // detection
    if (mutedCount_ == 0) mutedSince_ = now;
    if (sessionsFound_ > 0) noSessionSince_ = now;
    if (base_ == Mode::Processing) {
        const std::int64_t silentFor = std::min({now - playingSince_, now - lastLoud_, now - mutedSince_});
        if (playing_ && mutedCount_ > 0 && capture_ && (sink_ || render_) && silentFor > kSilentFallbackMs) {
            if (!silenceRetried_) {   // first, once: a fresh capture (the stream may predate it)
                silenceRetried_ = true;
                CloseCapture();
                capRetryAt_ = now;
                lastLoud_ = mutedSince_ = now;
                return;
            }
            // nothing comes through even compensated: put the app back, play it as is from now on
            RestoreAll();
            CloseCapture();
            CloseRender();
            volumeLatch_ = true;
            latchReason_ = "capture is silent while lowered";
            return;
        }
        const std::int64_t noneFor = std::min({now - playingSince_, now - lastLoud_, now - noSessionSince_});
        if (!noAudio_ && playing_ && sessionsFound_ == 0 && noneFor > kNoAudioMs) noAudio_ = true;
        if (noAudio_ && (sessionsFound_ > 0 || now - lastLoud_ < 500)) noAudio_ = false;
    } else if (base_ == Mode::VolumeOnly) {
        const std::int64_t noneFor = std::min(now - playingSince_, now - noSessionSince_);
        if (!noAudio_ && playing_ && sessionsFound_ == 0 && noneFor > kNoAudioMs) noAudio_ = true;
        if (noAudio_ && sessionsFound_ > 0) noAudio_ = false;
    }

    const Mode shown = noAudio_ && base_ != Mode::Idle ? Mode::NoAudio : base_;
    g.mode.store(static_cast<int>(shown));
    if (now >= nextStatus_) {
        nextStatus_ = now + kStatusEveryMs;
        UpdateStatus(now);
    }
}

void Worker::UpdateStatus(std::int64_t now) {
    char buf[320];
    const bool alive = now - g.lastHeartbeat.load(std::memory_order_relaxed) < kHeartbeatTimeoutMs;
    const char* paused = alive ? "" : ", paused (no game ticks)";
    const char* fileNote = fileError_ ? ", restore file not writable" : "";
    const std::string exe = ToUtf8(exe_);
    if (base_ == Mode::Idle) {
        std::snprintf(buf, sizeof buf, "audio: idle%s", fileNote);
    } else if (noAudio_) {
        std::snprintf(buf, sizeof buf, "audio: no audio from %s on this PC", exe.c_str());
    } else if (base_ == Mode::VolumeOnly) {
        const char* why = opts_.processAudio ? latchReason_.c_str() : "processing off in settings";
        std::snprintf(buf, sizeof buf, "audio: volume only (%s; %d sessions, volume %.2f%s%s)", why,
                      static_cast<int>(held_.size()), static_cast<double>(volCur_), paused, fileNote);
    } else if (sink_) {
        const auto w = static_cast<std::uint32_t>(ReadAcquire(&sinkRing_->write));
        const auto r = static_cast<std::uint32_t>(ReadAcquire(&sinkRing_->read));
        const std::uint32_t queued = std::min(w - r, ipc::kRingFrames);
        const char* state = !capture_ ? "capture not open" : mutedCount_ == 0 ? "app not lowered yet"
                            : feeding_ ? "feeding" : "holding";
        std::snprintf(buf, sizeof buf,
                      "audio: game sink, %s (pid %u, %d sessions at %.5f, x%.0f, queued %d ms, gated %llu, rms %.3f, direct %.2f%s%s)",
                      state, static_cast<unsigned>(pid_), mutedCount_, static_cast<double>(loweredTo_),
                      static_cast<double>(comp_), static_cast<int>(queued / kFramesPerMs),
                      static_cast<unsigned long long>(gated_), std::sqrt(rmsPow_), static_cast<double>(mix_),
                      stalled_ ? ", game stalled" : "", fileNote);
    } else if (!capture_ || !render_) {
        std::snprintf(buf, sizeof buf, "audio: processing, waiting (%s%s%s)",
                      !capture_ ? "capture not open" : "", !capture_ && !render_ ? ", " : "",
                      !render_ ? (renError_.empty() ? "output not open" : renError_.c_str()) : "");
    } else {
        const int latency = static_cast<int>((ringCount_ + lastPadding_) / kFramesPerMs);
        std::snprintf(buf, sizeof buf,
                      "audio: processing (pid %u, %d sessions at %.5f, x%.0f, latency %d ms, gated %llu, rms %.3f%s%s)",
                      static_cast<unsigned>(pid_), mutedCount_, static_cast<double>(loweredTo_),
                      static_cast<double>(comp_), latency, static_cast<unsigned long long>(gated_),
                      std::sqrt(rmsPow_), paused, fileNote);
    }
    SetStatus(buf);
}

void Worker::Run() {
    capEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    renEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ring_.assign(static_cast<size_t>(kRingCapFrames) * kChannels, 0.0f);
    scratch_.reserve(4096);
    sinkRing_ = opts_.gameRing;
    SetFeeding(false);
    radio_.SetSampleRate(static_cast<float>(kRate));
    radio_.SetGlideMs(opts_.glideMs);
    radio_.Reset();

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator_));
    if (FAILED(hr)) {
        SetStatus("audio: no audio devices (MMDeviceEnumerator failed)");
    } else {
        notify_ = Make<DeviceNotify>();
        if (notify_ && SUCCEEDED(enumerator_->RegisterEndpointNotificationCallback(notify_.Get())))
            notifyRegistered_ = true;
    }

    LoadRestoreFile();   // the game may have died with the app muted
    const std::int64_t start = NowMs();
    playingSince_ = mutedSince_ = noSessionSince_ = lastLoud_ = start;
    if (enumerator_ && !saved_.empty()) Scan(false, false);

    HANDLE wake = g.wake.load();
    for (;;) {
        HANDLE waits[4] = {stop_, wake, capEvent_, renEvent_};
        DWORD w = WaitForMultipleObjects(4, waits, FALSE, 20);
        if (w == WAIT_OBJECT_0 || w == WAIT_FAILED) break;
        if (!enumerator_) continue;
        Tick(NowMs());
    }

    SetFeeding(false);
    CloseCapture();
    CloseRender();
    if (enumerator_) RestoreAll();
    if (notifyRegistered_) enumerator_->UnregisterEndpointNotificationCallback(notify_.Get());
    notify_.Reset();
    enumerator_.Reset();
    held_.clear();
    CloseHandle(capEvent_);
    CloseHandle(renEvent_);
}

unsigned __stdcall ThreadMain(void* arg) {
    RunCtx* ctx = static_cast<RunCtx*>(arg);
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    try {
        auto worker = std::make_unique<Worker>(ctx->opts, ctx->stop);
        try {
            worker->Run();
        } catch (...) {
            SetStatus("audio: stopped after an internal error");
        }
    } catch (...) {
        SetStatus("audio: could not start (out of memory)");
    }
    g.mode.store(static_cast<int>(Mode::Idle));
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Public API

bool Start(const Options& o) {
    try {
        std::lock_guard<std::mutex> lock(g.ctl);
        if (g.thread) return true;
        if (!g.wake.load()) g.wake.store(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        auto* ctx = new RunCtx();
        ctx->opts = o;
        ctx->stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ctx->stop || !g.wake.load()) {
            if (ctx->stop) CloseHandle(ctx->stop);
            delete ctx;
            return false;
        }
        g.deviceChanged = false;
        g.mode.store(static_cast<int>(Mode::Idle));
        SetStatus("audio: starting");
        uintptr_t t = _beginthreadex(nullptr, 0, ThreadMain, ctx, 0, nullptr);
        if (!t) {
            CloseHandle(ctx->stop);
            delete ctx;
            SetStatus("audio: could not start its thread");
            return false;
        }
        g.thread = reinterpret_cast<HANDLE>(t);
        g.run = ctx;
        return true;
    } catch (...) {
        return false;
    }
}

void Stop() {
    try {
        std::lock_guard<std::mutex> lock(g.ctl);
        if (!g.thread) return;
        SetEvent(g.run->stop);
        // The thread restores the app's sessions before it returns. If it cannot finish in time (Stop called under
        // the loader lock, say), leave it its context rather than free it under it; the restore file covers us.
        if (WaitForSingleObject(g.thread, 1500) == WAIT_OBJECT_0) {
            CloseHandle(g.run->stop);
            delete g.run;
        }
        CloseHandle(g.thread);
        g.thread = nullptr;
        g.run = nullptr;
        g.mode.store(static_cast<int>(Mode::Idle));
        SetStatus("audio: stopped");
    } catch (...) {
    }
}

void SetSource(std::uint32_t pid, const std::wstring& exeName, bool mediaPlaying) {
    try {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(g.srcMu);
            if (g.pid != pid || g.exe != exeName) {
                g.pid = pid;
                g.exe = exeName;
                ++g.srcGen;
                changed = true;
            }
        }
        if (g.playing.exchange(mediaPlaying) != mediaPlaying) changed = true;
        if (changed) Wake();
    } catch (...) {
    }
}

void SetTarget(const dsp::Params& p) {
    g.gain.store(p.gain, std::memory_order_relaxed);
    g.outside.store(p.outside, std::memory_order_relaxed);
    g.carTone.store(p.carTone, std::memory_order_relaxed);
}

void Heartbeat() { g.lastHeartbeat.store(NowMs(), std::memory_order_relaxed); }

void SetGameSink(bool on) {
    if (g.gameSink.exchange(on) != on) Wake();
}

void SetDirectTarget(float mix) { g.directTarget.store(mix, std::memory_order_relaxed); }

float DirectNow() { return g.directNow.load(std::memory_order_relaxed); }

Mode CurrentMode() { return static_cast<Mode>(g.mode.load()); }

std::string Status() {
    try {
        std::lock_guard<std::mutex> lock(g.statusMu);
        return g.status;
    } catch (...) {
        return "audio: ?";
    }
}

}  // namespace sr::audio
