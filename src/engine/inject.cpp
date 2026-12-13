// Spotify through the game's own audio: see inject.hpp. Port of c4k3ss/GTA-VI-Spotify-Radio asi/src/inject.rs
// (v0.3.2-rc.3, MIT, see THIRD_PARTY.md), for GTA VI Xbox build 1.0.2.1:
// - the wave player's GenerateFrame is slot 0 of its vtable (image+0x65f4e20 -> image+0x34eb0). Each mixer tick it
//   decodes 256 frames per channel into the mixer's channel buffers `[[image+0xa923120] + 0x28] + slot * 0x400`
//   (256 floats); slots = u16 at wave player +0x08 + 2i (count u16 at +0x78, 0xffff = unused). It returns 0 (al)
//   when it produced nothing.
// - wave player +0x34 (u16) = the sound id of the station it plays for (station +0x08, read live: the game gives the
//   clone one the first time it plays, 0xffff until then).
// - mixer tick: u32 at `[image+0xa924088] + 0x1548`.
// Our hook runs the game's GenerateFrame, then for wave players of our station overwrites what it wrote with one
// 256-frame block of Spotify per tick (inject_block.hpp), raised by the carrier song's headroom (wave player +0xec),
// which the game takes off again after the wave player.
//
// Differences from inject.rs: slots are bounds-checked and every game memory access is SEH-guarded; the hook passes
// rcx/rdx/r8/r9 through; the overlap's first tick is handled too; fades at underruns and jumps; the sound comes from
// spotify_radio_audio.exe through shared memory instead of a capture thread in the game.
//
// The hook runs on the game's audio thread: no locks the plugin thread can hold, no allocation, no logging, no
// exceptions. The plugin thread's mutex below guards Start / Stop / Status only.
#include "inject.hpp"

#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "../audio.hpp"
#include "../shared.hpp"
#include "inject_block.hpp"
#include "station.hpp"

namespace sr::inject {
namespace {

using namespace detail;

constexpr std::uintptr_t kVtWavePlayer = 0x65f4e20;   // vtable slot 0: GenerateFrame
constexpr std::uintptr_t kFnGenerate = 0x34eb0;
constexpr std::uintptr_t kGOut = 0xa923120;           // [g] + 0x28 = mixer channel buffers
constexpr std::uintptr_t kGAudio = 0xa924088;         // [g] + 0x1548 = mixer tick
constexpr std::uintptr_t kOutBufs = 0x28;
constexpr std::uintptr_t kAudioTick = 0x1548;
constexpr std::uintptr_t kWpSlots = 0x08;
constexpr std::uintptr_t kWpSoundId = 0x34;
constexpr std::uintptr_t kWpChannels = 0x78;
constexpr std::uintptr_t kWpHeadroom = 0xec;          // f32 dB, the carrier song's headroom
constexpr std::uintptr_t kStSoundId = 0x08;
constexpr std::uintptr_t kStAsset = 0x360;            // station -> asset record
constexpr std::uintptr_t kAsEffect = 0x2c;            // asset: stereo submix effect, 0xffffffff = none
constexpr std::uintptr_t kSlotBytes = 0x400;          // 256 floats per mixer channel buffer
constexpr std::uint32_t kMaxSlot = 0x2000;            // sanity cap on a slot index (8 MB of buffers)
constexpr int kMaxChannels = 8;
constexpr int kSpinMax = 20000;                       // waiting for the tick's builder (microseconds)

using Generate = std::uintptr_t (*)(std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t);

// --- shared with the hook (atomics only) ---
std::atomic<std::uintptr_t> g_image{0}, g_slot{0}, g_clone{0};
std::atomic<Generate> g_orig{nullptr};
std::atomic<ipc::GameRing*> g_ring{nullptr};
std::atomic<float> g_gain{1.0f};
std::atomic<long> g_inflight{0};
std::atomic<std::uint64_t> g_calls{0}, g_hits{0}, g_lost{0}, g_faults{0}, g_badSlots{0};
std::atomic<std::uint64_t> g_lastPlayed{0};             // GetTickCount64 of the last wave player of ours, 0 = never
std::atomic<float> g_carrierDb{NAN};
std::atomic<std::uint32_t> g_clock{0xffffffffu};        // tick being built / built
std::atomic<std::uint32_t> g_ready{0xffffffffu};        // tick whose block is complete
std::atomic<std::uintptr_t> g_obBase{0}, g_obEnd{0};    // the channel buffers' memory region (bounds)

BlockBuilder g_builder;   // the tick's builder only (ordered by g_clock)
Census g_census;
float g_blk[2][kFrames * 3];          // per tick parity: L, R, mono
const float g_silent[kFrames * 3] = {};

// --- plugin thread ---
std::mutex g_mu;
bool g_installed = false;
std::atomic<bool> g_installedFlag{false};
std::string g_error, g_note;

template <class T>
T Rd(std::uintptr_t a) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof v);
    return v;
}

int AvFilter(unsigned code) {
    return code == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

bool SafeRead64(std::uintptr_t a, std::uintptr_t* out) {
    __try {
        *out = Rd<std::uintptr_t>(a);
        return true;
    } __except (AvFilter(GetExceptionCode())) {
        return false;
    }
}

bool WriteSlot(std::uintptr_t slot, std::uintptr_t v) {
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(slot), 8, PAGE_READWRITE, &old)) return false;
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(slot), static_cast<LONG64>(v));
    DWORD tmp = 0;
    VirtualProtect(reinterpret_cast<void*>(slot), 8, old, &tmp);
    return true;
}

// The mixer channel buffer of `slot` lies inside committed, writable memory (the region is looked up once per
// buffer base). The reference writes without this check.
bool SlotOk(std::uintptr_t ob, std::uint32_t slot) {
    if (slot >= kMaxSlot) return false;
    if (g_obBase.load(std::memory_order_acquire) != ob) {
        MEMORY_BASIC_INFORMATION mbi{};
        std::uintptr_t end = 0;
        if (VirtualQuery(reinterpret_cast<const void*>(ob), &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
            !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
            (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
            end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        g_obEnd.store(end, std::memory_order_relaxed);
        g_obBase.store(ob, std::memory_order_release);
    }
    return ob + (static_cast<std::uintptr_t>(slot) + 1) * kSlotBytes <= g_obEnd.load(std::memory_order_relaxed);
}

void BuildBlock(float* blk) {
    ipc::GameRing* ring = g_ring.load(std::memory_order_acquire);
    if (!ring) {
        std::fill(blk, blk + 3 * kFrames, 0.0f);
        return;
    }
    const auto w = static_cast<std::uint32_t>(ReadAcquire(&ring->write));
    const bool feeding = ReadAcquire(&ring->feeding) != 0;
    g_builder.Build(ring->data, ipc::kRingFrames - 1, w, feeding, g_gain.load(std::memory_order_relaxed), blk);
    WriteRelease(&ring->read, static_cast<LONG>(g_builder.Read()));
}

void ReplaceInner(std::uintptr_t wp) {
    const std::uintptr_t clone = g_clone.load(std::memory_order_relaxed);
    if (!clone) return;
    const auto target = Rd<std::uint16_t>(clone + kStSoundId);
    if (target == 0xffff || Rd<std::uint16_t>(wp + kWpSoundId) != target) return;
    const std::uintptr_t image = g_image.load(std::memory_order_relaxed);
    const auto g = Rd<std::uintptr_t>(image + kGOut);
    if (!g) return;
    const auto ob = Rd<std::uintptr_t>(g + kOutBufs);
    if (!ob) return;
    const auto a = Rd<std::uintptr_t>(image + kGAudio);
    if (!a) return;
    const auto tick = Rd<std::uint32_t>(a + kAudioTick);
    g_hits.fetch_add(1, std::memory_order_relaxed);
    g_lastPlayed.store(GetTickCount64(), std::memory_order_relaxed);

    // One block per tick, built by whoever of the station's wave players comes first; the others wait for it.
    const unsigned par = tick & 1;
    std::uint32_t old = g_clock.load(std::memory_order_acquire);
    bool lost = false;
    if (old != tick && g_clock.compare_exchange_strong(old, tick, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        g_census.Close(tick);
        BuildBlock(g_blk[par]);
        g_ready.store(tick, std::memory_order_release);
    } else {
        int n = 0;
        while (g_ready.load(std::memory_order_acquire) != tick) {
            if (++n > kSpinMax) {   // the builder takes too long: this one gets silence (never the carrier)
                g_lost.fetch_add(1, std::memory_order_relaxed);
                lost = true;
                break;
            }
            _mm_pause();
        }
    }

    // The game plays this wave player at -headroom: raise our block by it (per wave player: two of the station's
    // can overlap at a song change, each with its own song's headroom).
    const auto h = Rd<float>(wp + kWpHeadroom);
    const bool silent = g_census.Register(tick, wp, FloatToBits(h), lost);
    float hg = 1.0f;
    if (RealHeadroom(h)) {
        hg = std::pow(10.0f, h / 20.0f);
        if (!silent) g_carrierDb.store(h, std::memory_order_relaxed);
    }
    const float* blk = silent ? g_silent : g_blk[par];
    const int ch = std::min<int>(Rd<std::uint16_t>(wp + kWpChannels), kMaxChannels);
    for (int i = 0; i < ch; ++i) {
        const auto slot = Rd<std::uint16_t>(wp + kWpSlots + 2 * static_cast<std::uintptr_t>(i));
        if (slot == 0xffff) continue;
        if (!SlotOk(ob, slot)) {
            g_badSlots.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const float* src = ch == 1 ? blk + 2 * kFrames : blk + (i & 1) * kFrames;
        auto* dst = reinterpret_cast<float*>(ob + static_cast<std::uintptr_t>(slot) * kSlotBytes);
        for (int k = 0; k < kFrames; ++k) dst[k] = src[k] * hg;
    }
}

void Replace(std::uintptr_t wp) {
    __try {
        ReplaceInner(wp);
    } __except (AvFilter(GetExceptionCode())) {
        g_faults.fetch_add(1, std::memory_order_relaxed);
    }
}

// Slot 0 of the wave player vtable. The game's function first, its rax passed back as it is.
std::uintptr_t Hook(std::uintptr_t wp, std::uintptr_t a2, std::uintptr_t a3, std::uintptr_t a4) {
    g_inflight.fetch_add(1, std::memory_order_seq_cst);
    const std::uintptr_t r = g_orig.load(std::memory_order_relaxed)(wp, a2, a3, a4);
    g_calls.fetch_add(1, std::memory_order_relaxed);
    if ((r & 0xff) != 0) Replace(wp);
    g_inflight.fetch_sub(1, std::memory_order_seq_cst);
    return r;
}

std::string Hex(std::uintptr_t v) {
    char b[32];
    std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
    return b;
}

// The clone's asset must name no submix effect (VI-Patch: the known one plays the left channel on both sides);
// the station setup zeroes the asset's +0x18..+0x40, and 0 is not "none". (inject.rs install)
// Returns the effect it replaced, 0xffffffff if there was none to replace, 0 if unreadable.
std::uint32_t ClearCloneEffect(std::uintptr_t clone) {
    __try {
        const auto asset = Rd<std::uintptr_t>(clone + kStAsset);
        if (!asset) return 0xffffffffu;
        auto* effect = reinterpret_cast<volatile std::uint32_t*>(asset + kAsEffect);
        const std::uint32_t was = *effect;
        if (was != 0xffffffffu) *effect = 0xffffffffu;
        return was;
    } __except (AvFilter(GetExceptionCode())) {
        return 0;
    }
}

std::uint32_t SafeSoundId(std::uintptr_t clone) {
    __try {
        return clone ? Rd<std::uint16_t>(clone + kStSoundId) : 0x10000u;
    } __except (AvFilter(GetExceptionCode())) {
        return 0x10000u;
    }
}

void RefreshClone() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_installed) return;
    if (const std::uintptr_t c = station::Clone()) g_clone.store(c, std::memory_order_relaxed);
}

}  // namespace

bool Start(std::uintptr_t image) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_installed) return true;
    g_note.clear();
    if (!image) {
        g_error = "no game image";
        return false;
    }
    const std::uintptr_t clone = station::Clone();
    if (!clone) {
        g_error = "no station clone yet";
        return false;
    }
    const std::uintptr_t slot = image + kVtWavePlayer;
    std::uintptr_t cur = 0;
    if (!SafeRead64(slot, &cur)) {
        g_error = "wave player vtable unreadable (other game build); not installed";
        return false;
    }
    if (cur != image + kFnGenerate) {
        g_error = "wave player vtable slot 0 reads image+" + Hex(cur - image) + " (want image+" + Hex(kFnGenerate) +
                  "): other game build or another hook; not installed";
        return false;
    }
    ipc::GameRing* ring = audio::OpenGameRing();
    if (!ring) {
        g_error = "no game sink ring (audio not started)";
        return false;
    }
    if (const std::uint32_t was = ClearCloneEffect(clone); was != 0xffffffffu) {
        char b[64];
        std::snprintf(b, sizeof b, "clone asset effect 0x%x -> none", was);
        g_note = b;
    }

    // fresh state (no hook call can be running: not installed, or Stop waited for them)
    g_census.Reset();
    g_builder.Reset(static_cast<std::uint32_t>(ReadAcquire(&ring->write)));
    g_builder.SetGainNow(g_gain.load());
    g_builder.blocks = g_builder.underruns = g_builder.skips = 0;
    g_calls = g_hits = g_lost = g_faults = g_badSlots = 0;
    g_lastPlayed = 0;
    g_carrierDb = NAN;
    g_clock = g_ready = 0xffffffffu;
    g_obBase = g_obEnd = 0;
    std::memset(g_blk, 0, sizeof g_blk);
    g_image = image;
    g_clone = clone;
    g_ring.store(ring, std::memory_order_release);
    g_orig.store(reinterpret_cast<Generate>(image + kFnGenerate), std::memory_order_seq_cst);   // before the slot

    const auto hook = reinterpret_cast<std::uintptr_t>(&Hook);
    std::uintptr_t back = 0;
    if (!WriteSlot(slot, hook) || !SafeRead64(slot, &back) || back != hook) {
        if (back == hook) WriteSlot(slot, image + kFnGenerate);
        g_ring.store(nullptr);
        g_clone = 0;
        audio::CloseGameRing(ring);
        g_error = "could not write the wave player vtable slot; not installed";
        return false;
    }
    g_slot = slot;
    g_installed = true;
    g_installedFlag = true;
    g_error.clear();
    // the carrier: our station's music stream may be created now (everything it plays is written over)
    station::SetCarrier(true);
    return true;
}

void Stop() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_installed) return;
    station::SetCarrier(false);   // the station's music is blocked again
    const std::uintptr_t slot = g_slot, image = g_image;
    const auto hook = reinterpret_cast<std::uintptr_t>(&Hook);
    std::uintptr_t cur = 0;
    if (SafeRead64(slot, &cur) && cur == hook) {
        WriteSlot(slot, image + kFnGenerate);
    } else {
        g_error = "vtable slot no longer ours (" + Hex(cur) + "); left as it is";
    }
    // calls still in our code: let them finish (they keep writing our audio, never the carrier's)
    const ULONGLONG t0 = GetTickCount64();
    while (g_inflight.load() != 0 && GetTickCount64() - t0 < 500) Sleep(1);
    Sleep(50);   // a call that read the slot just before the write but has not counted itself yet
    const bool drained = g_inflight.load() == 0;
    g_installed = false;
    g_installedFlag = false;
    g_clone = 0;
    ipc::GameRing* ring = g_ring.exchange(nullptr);
    if (drained) {
        audio::CloseGameRing(ring);   // else leave it mapped: a straggler may still read it
    } else {
        g_error = "wave player calls still in our code after 500 ms";
    }
}

bool Installed() { return g_installedFlag.load(); }

std::uint64_t MsSinceGamePlayed() {
    RefreshClone();
    const std::uint64_t last = g_lastPlayed.load(std::memory_order_relaxed);
    if (!last) return ~0ull;
    const std::uint64_t now = GetTickCount64();
    return now > last ? now - last : 0;
}

void SetGain(float gain) {
    if (!(gain >= 0.0f)) gain = 0.0f;   // NaN too
    g_gain.store(std::fmin(gain, 1.0f), std::memory_order_relaxed);
    RefreshClone();
}

std::string Status() {
    RefreshClone();
    std::lock_guard<std::mutex> lock(g_mu);
    char buf[512];
    if (!g_installed) {
        std::snprintf(buf, sizeof buf, "inject: not in%s%s", g_error.empty() ? "" : " (",
                      g_error.empty() ? "" : (g_error + ")").c_str());
        return buf;
    }
    const ipc::GameRing* ring = g_ring.load();
    const auto w = ring ? static_cast<std::uint32_t>(ReadAcquire(&ring->write)) : 0u;
    const bool feeding = ring && ReadAcquire(&ring->feeding) != 0;
    const float comp = ring ? ring->comp : 0.0f;
    const long gated = ring ? ring->gated : 0;
    const auto r = ring ? static_cast<std::uint32_t>(ReadAcquire(&ring->read)) : 0u;
    const std::uint32_t queued = std::min(w - r, ipc::kRingFrames);
    const std::uint32_t sid = SafeSoundId(g_clone.load());
    std::snprintf(buf, sizeof buf,
                  "inject: in (sound id 0x%x%s, calls %llu, hits %llu, blocks %llu, underruns %llu, skips %llu, "
                  "lost %llu, overlap %llu ticks, muted %llu, first-tick %llu, out of order %llu, bad slots %llu, "
                  "faults %llu, queued %u ms, gain %.2f, carrier headroom %+.2f dB; helper %s x%.0f gated %ld)%s%s",
                  sid, sid == 0xffff ? " = none yet" : sid > 0xffff ? " unreadable" : "",
                  static_cast<unsigned long long>(g_calls.load()), static_cast<unsigned long long>(g_hits.load()),
                  static_cast<unsigned long long>(g_builder.blocks.load()),
                  static_cast<unsigned long long>(g_builder.underruns.load()),
                  static_cast<unsigned long long>(g_builder.skips.load()),
                  static_cast<unsigned long long>(g_lost.load()),
                  static_cast<unsigned long long>(g_census.overlapTicks.load()),
                  static_cast<unsigned long long>(g_census.muted.load()),
                  static_cast<unsigned long long>(g_census.firstTick.load()),
                  static_cast<unsigned long long>(g_census.outOfOrder.load()),
                  static_cast<unsigned long long>(g_badSlots.load()), static_cast<unsigned long long>(g_faults.load()),
                  queued / 48, static_cast<double>(g_gain.load()), static_cast<double>(g_carrierDb.load()),
                  feeding ? "feeding" : "not feeding", static_cast<double>(comp), gated,
                  g_note.empty() ? "" : "; ", g_note.c_str());
    return buf;
}

}  // namespace sr::inject
