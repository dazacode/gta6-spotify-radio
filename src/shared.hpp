// Shared memory between the plugin (inside the game) and spotify_radio_audio.exe (the audio engine, outside it).
// Inside vodka.exe, Windows' process-loopback capture comes back silent (the port's layer sits on the audio APIs),
// so the engine runs as its own small process. The plugin writes targets; the helper writes its status.
#pragma once
#include <windows.h>

#include <cstdint>

namespace sr::ipc {

constexpr std::uint32_t kMagic = 0x53524144;   // "SRAD"
constexpr std::uint32_t kVersion = 3;          // 2: the game sink ring; 3: the direct mix

// The game sink: captured, compensated sound for the game's wave player hook (engine/inject.cpp).
// One writer (the helper's audio thread), one reader (the hook, on the game's audio thread). Interleaved stereo
// float at 48 kHz. The counters are frames mod 2^32; a reader more than kRingFrames behind has been lapped.
constexpr std::uint32_t kRingFrames = 1u << 16;   // 1.37 s

struct GameRing {
    volatile LONG write;     // frames written; stored (release) after the samples
    LONG pad0[15];           // own cache line
    volatile LONG read;      // frames played (the hook); the helper reads it only for its status
    LONG pad1[15];
    volatile LONG feeding;   // helper: 1 = the app is lowered and compensated sound goes in; 0 = the hook plays silence
    volatile LONG gated;     // helper: packets dropped by the peak gate (the app's volume was not where we set it)
    volatile float comp;     // helper: the capture gain in use (1 / the app's session volume), for the log
    LONG pad2[13];
    float data[kRingFrames * 2];
};

struct Shared {
    std::uint32_t magic, version;
    volatile LONG heartbeat;   // the plugin bumps it every game tick
    volatile LONG quit;        // 1: stop, give the app its sound back, exit
    volatile float gain, outside, carTone;

    // Source, written under a sequence lock: odd while being written.
    volatile LONG sourceSeq;
    std::uint32_t pid;
    std::uint32_t playing;
    wchar_t exe[64];

    // Status from the helper, same lock.
    volatile LONG statusSeq;
    std::int32_t mode;
    char status[256];

    // The plugin: 1 = the sound goes into `ring` for the game (no output of the helper's own, no DSP).
    volatile LONG gameSink;
    // Seamless: in game sink mode the helper's own output runs too, at `directNow` (0..1), and the hook at the rest.
    // The plugin asks for it (pause menu: 1); the helper also takes over by itself when the hook stops reading.
    volatile float directTarget;   // plugin; < 0: never take over (the player tuned elsewhere)
    volatile float directNow;      // helper: the mix in use, ramped
    GameRing ring;
};

inline void MappingName(wchar_t* out, std::size_t n, DWORD gamePid) {
    swprintf_s(out, n, L"Local\\spotify_radio_%lu", static_cast<unsigned long>(gamePid));
}

}  // namespace sr::ipc
