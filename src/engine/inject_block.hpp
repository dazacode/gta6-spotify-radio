// The parts of inject.cpp that touch no game memory, so they can be checked offline: building one mixer tick's
// block from the game sink ring, and the census of our wave players per tick (who gets silence while the carrier's
// next song starts). Everything here runs on the game's audio thread: no locks, no allocation, no exceptions.
// Port of c4k3ss/GTA-VI-Spotify-Radio asi/src/inject.rs (MIT, see THIRD_PARTY.md), with fades added.
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace sr::inject::detail {

constexpr int kFrames = 256;                 // one mixer tick (48000 / 256 = 187.5 ticks/s)
constexpr std::uint32_t kPreroll = 2304;     // start (again) once 48 ms are queued
constexpr std::uint32_t kHigh = 9600;        // more than 200 ms queued: drop back to kPreroll (low lag)
constexpr int kFade = 240;                   // 5 ms: fades at underrun start / end and jumps
constexpr float kHeadroomMax = 24.0f;        // dB; anything else at wave player +0xec is not a headroom
constexpr float kSampleLimit = 4.0f;         // last guard before the game's mixer (NaN -> 0)

inline bool RealHeadroom(float h) { return std::isfinite(h) && std::fabs(h) <= kHeadroomMax; }
inline float BitsToFloat(std::uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; }
inline std::uint32_t FloatToBits(float f) { std::uint32_t b; std::memcpy(&b, &f, 4); return b; }

// Builds blocks: L[256], R[256], mono[256]. Owned by one thread at a time (the tick's builder, ordered by the
// CLOCK compare-exchange in inject.cpp).
class BlockBuilder {
public:
    // A raised-cosine ramp, 0 -> 1 over kFade samples.
    BlockBuilder() {
        for (int k = 0; k < kFade; ++k) ramp_[k] = 0.5f - 0.5f * std::cos(3.14159265f * (k + 0.5f) / kFade);
    }

    // Start (again) from the writer's position: nothing queued is played.
    void Reset(std::uint32_t w) {
        r_ = w;
        primed_ = playing_ = false;
    }
    void SetGainNow(float g) { gain_ = g; }

    // ring: kRingFrames * 2 floats (mask = kRingFrames - 1); w: frames written (acquired); feeding: the helper's flag;
    // gainTarget: SetGain. out: 3 * kFrames.
    void Build(const float* ring, std::uint32_t mask, std::uint32_t w, bool feeding, float gainTarget, float* out) {
        const std::uint32_t size = mask + 1;
        std::uint32_t avail = w - r_;
        enum { Silence, Play, FadeOut } what = Silence;
        bool fadeIn = false, jump = false;
        std::uint32_t rOld = r_, n = 0;
        if (!feeding || avail > size) {
            // not fed (any more), or lapped. Still playing with a reserve left: fade that out (not after a lap: torn)
            if (playing_ && avail <= size && avail >= static_cast<std::uint32_t>(kFade)) {
                what = FadeOut;
                n = std::min<std::uint32_t>(avail, kFrames);
            }
            if (what != FadeOut) r_ = w;
            primed_ = false;
        } else {
            if (avail > kHigh) {   // a stall left too much queued: jump ahead (crossfaded below)
                rOld = r_;
                jump = playing_;
                r_ = w - kPreroll;
                avail = kPreroll;
                skips.fetch_add(1, std::memory_order_relaxed);
            }
            if (!primed_ && avail >= kPreroll) primed_ = true;
            if (primed_) {
                // kFade frames stay in reserve, so an underrun can fade real sound out instead of cutting it
                if (avail >= static_cast<std::uint32_t>(kFrames + kFade)) {
                    what = Play;
                    fadeIn = !playing_;
                } else {
                    primed_ = false;
                    underruns.fetch_add(1, std::memory_order_relaxed);
                    if (playing_ && avail >= static_cast<std::uint32_t>(kFade)) {
                        what = FadeOut;
                        n = std::min<std::uint32_t>(avail, kFrames);
                    }
                }
            }
        }

        // the output gain: smoothly towards SetGain's value (time constant ~20 ms), linear within the block
        const float g0 = gain_;
        float g1 = g0 + (gainTarget - g0) * 0.25f;
        if (std::fabs(gainTarget - g1) < 1e-4f) g1 = gainTarget;
        gain_ = g1;
        const float dg = (g1 - g0) / kFrames;

        float* L = out;
        float* R = out + kFrames;
        float* M = out + 2 * kFrames;
        if (what == Silence) {
            std::fill(out, out + 3 * kFrames, 0.0f);
            playing_ = false;
            return;
        }
        for (int k = 0; k < kFrames; ++k) {
            float env = 1.0f, l = 0.0f, rr = 0.0f;
            if (what == FadeOut) {
                if (static_cast<std::uint32_t>(k) < n) {
                    env = 1.0f - static_cast<float>(k + 1) / static_cast<float>(n);   // to 0 at the last real frame
                    const std::uint32_t at = ((r_ + k) & mask) * 2;
                    l = ring[at];
                    rr = ring[at + 1];
                } else {
                    env = 0.0f;
                }
            } else {
                const std::uint32_t at = ((r_ + k) & mask) * 2;
                l = ring[at];
                rr = ring[at + 1];
                if (k < kFade) {
                    const float up = ramp_[k];
                    if (jump) {   // crossfade from where we were into where we jumped to
                        const std::uint32_t old = ((rOld + k) & mask) * 2;
                        l = ring[old] * (1.0f - up) + l * up;
                        rr = ring[old + 1] * (1.0f - up) + rr * up;
                    } else if (fadeIn) {
                        env = up;
                    }
                }
            }
            const float gk = (g0 + dg * k) * env;
            l = Clean(l * gk);
            rr = Clean(rr * gk);
            L[k] = l;
            R[k] = rr;
            M[k] = (l + rr) * 0.5f;
        }
        if (what == FadeOut) {
            r_ += n;
            playing_ = false;
            if (!feeding) r_ = w;   // the rest is not ours to play
        } else {
            r_ += kFrames;
            playing_ = true;
            blocks.fetch_add(1, std::memory_order_relaxed);
        }
    }

    std::uint32_t Read() const { return r_; }
    std::uint32_t Queued(std::uint32_t w) const { return w - r_; }
    bool Playing() const { return playing_; }

    // counters (Status reads them on another thread)
    std::atomic<std::uint64_t> blocks{0}, underruns{0}, skips{0};

private:
    static float Clean(float x) {
        if (!(x == x)) return 0.0f;   // NaN
        // A soft knee from -1 dBFS: peaks never pass full scale, so the game's mix has nothing to crush.
        constexpr float kKnee = 0.89f;
        const float a = std::fabs(x);
        if (a <= kKnee) return x;
        const float y = kKnee + (1.0f - kKnee) * std::tanh((std::min(a, kSampleLimit) - kKnee) / (1.0f - kKnee));
        return x < 0.0f ? -y : y;
    }
    float ramp_[kFade];
    std::uint32_t r_ = 0;
    bool primed_ = false, playing_ = false;
    float gain_ = 1.0f;
};

// The wave player that gets silence in the next tick, from the tick before it (gap: nothing of ours ran in
// between): with exactly two of ours of different songs (headroom bits), the one that had been playing alone
// (solo) is the carrier's outgoing song. Anything else keeps our audio in all of them. (inject.rs outgoing)
inline std::uintptr_t Outgoing(std::uint32_t n, const std::uintptr_t wp[2], const std::uint32_t hb[2],
                               std::uintptr_t solo, bool gap) {
    if (gap || n != 2 || solo == 0 || wp[0] == wp[1] || hb[0] == hb[1] || !RealHeadroom(BitsToFloat(hb[0])) ||
        !RealHeadroom(BitsToFloat(hb[1])))
        return 0;
    if (wp[0] == solo) return wp[0];
    if (wp[1] == solo) return wp[1];
    return 0;
}

// Our wave players per mixer tick. Close() by the tick's builder before its block; Register() by every wave player
// of ours after the block is ready.
struct Census {
    std::atomic<bool> lock{false};
    std::atomic<std::uint32_t> at{0}, n{0};
    std::atomic<std::uintptr_t> wp[2]{};
    std::atomic<std::uint32_t> hb[2]{};
    std::atomic<std::uint32_t> tag[2]{};      // the tick slot i was filled in (published after wp/hb/carried)
    std::atomic<bool> carried[2]{};           // slot i got our block (not silence)
    std::atomic<std::uintptr_t> mute{0};      // MUTE_WP: silence for it this tick
    std::atomic<std::uintptr_t> solo{0};      // SOLO_WP: the one alone in the tick before (0 after a gap)
    std::atomic<std::uint64_t> overlapTicks{0}, outOfOrder{0}, muted{0}, firstTick{0};

    void Reset() {
        lock = false;
        at = 0;
        n = 0;
        for (int i = 0; i < 2; ++i) {
            wp[i] = 0;
            hb[i] = 0;
            tag[i] = 0xffffffffu;
            carried[i] = false;
        }
        mute = 0;
        solo = 0;
        overlapTicks = outOfOrder = muted = firstTick = 0;
    }

    // The tick's builder: count the tick before into MUTE_WP / SOLO_WP.
    void Close(std::uint32_t tick) {
        if (lock.exchange(true, std::memory_order_acquire)) {
            outOfOrder.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const std::uint32_t was = at.exchange(tick, std::memory_order_relaxed);
        const std::uint32_t cnt = n.exchange(0, std::memory_order_relaxed);
        const bool gap = tick - was > 1;
        const std::uintptr_t w[2] = {wp[0].load(std::memory_order_relaxed), wp[1].load(std::memory_order_relaxed)};
        const std::uint32_t h[2] = {hb[0].load(std::memory_order_relaxed), hb[1].load(std::memory_order_relaxed)};
        mute.store(Outgoing(cnt, w, h, solo.load(std::memory_order_relaxed), gap), std::memory_order_relaxed);
        if (gap) {
            solo.store(0, std::memory_order_relaxed);
        } else if (cnt == 1) {
            solo.store(w[0], std::memory_order_relaxed);
        }
        if (cnt >= 2) overlapTicks.fetch_add(1, std::memory_order_relaxed);
        lock.store(false, std::memory_order_release);
    }

    // A wave player of ours in `tick` (after the block is ready). Returns true if it must get silence:
    // it is MUTE_WP (the outgoing song, known from the tick before), or - our improvement - it is the second of
    // ours in the FIRST tick of a carrier song change and the first one already carries our block this tick.
    // lost: it gave up waiting for the block (gets silence, not registered).
    bool Register(std::uint32_t tick, std::uintptr_t self, std::uint32_t selfHb, bool lost) {
        if (lost) return true;
        bool silent = self == mute.load(std::memory_order_relaxed);
        if (silent) muted.fetch_add(1, std::memory_order_relaxed);
        if (at.load(std::memory_order_relaxed) != tick) {   // a newer tick's builder closed ours already
            outOfOrder.fetch_add(1, std::memory_order_relaxed);
            return silent;
        }
        const std::uint32_t i = n.fetch_add(1, std::memory_order_relaxed);
        if (i == 1 && !silent) {
            // read slot 0 as published for this tick (tag before and after: it may be refilled by a newer tick)
            if (tag[0].load(std::memory_order_acquire) == tick) {
                const std::uintptr_t first = wp[0].load(std::memory_order_relaxed);
                const std::uint32_t firstHb = hb[0].load(std::memory_order_relaxed);
                const bool firstCarried = carried[0].load(std::memory_order_relaxed);
                std::atomic_thread_fence(std::memory_order_acquire);
                const std::uintptr_t s = solo.load(std::memory_order_relaxed);
                if (tag[0].load(std::memory_order_relaxed) == tick && firstCarried && first != self && s != 0 &&
                    (first == s) != (self == s) && firstHb != selfHb && RealHeadroom(BitsToFloat(firstHb)) &&
                    RealHeadroom(BitsToFloat(selfHb))) {
                    silent = true;
                    firstTick.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        if (i < 2) {
            wp[i].store(self, std::memory_order_relaxed);
            hb[i].store(selfHb, std::memory_order_relaxed);
            carried[i].store(!silent, std::memory_order_relaxed);
            tag[i].store(tick, std::memory_order_release);
        }
        // a newer builder may have closed the tick meanwhile: the counts can be off (inject.rs OUT_OF_ORDER)
        if (at.load(std::memory_order_relaxed) != tick) outOfOrder.fetch_add(1, std::memory_order_relaxed);
        return silent;
    }
};

}  // namespace sr::inject::detail
