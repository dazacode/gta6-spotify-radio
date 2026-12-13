// Takes the media app's sound and plays it "through the car".
//
// Processing mode: WASAPI process loopback of the app's process tree (Windows 10 2004+). While we play it, the app's
// own audio sessions are turned down to -80 dB in the Windows mixer (and unmuted if they were muted). The session
// volume applies before the loopback tap, so the float capture is the app's sound 10000x smaller, still exact; it is
// multiplied back by 1 / the volume set. (Mute or volume 0 silence the capture: no packets at all.) A compensated
// packet louder than kPeakMax means the volume is not where we set it (Windows ramping it, someone raising it): it is
// dropped and feeding pauses briefly.
// Where the compensated sound goes:
//   - game sink (SetGameSink(true)): into the shared ring for the game's wave player hook (engine/inject.cpp),
//     raw: no DSP, no output of our own (the game does the car, distance and radio volume);
//   - otherwise: through dsp::CarRadio to the default output device (the fallback).
// If the capture stays silent while the app is lowered and media says it is playing, it puts the app back and
// drops to volume mode.
// Volume mode: the app plays as is; only its session volume follows gain (fades, distance, menus).
// Either way the app's original mute and volume are written to restoreFile before they are changed and put back
// on Stop, and on the next Start if the game died first.
#pragma once
#include <cstdint>
#include <string>

#include "dsp.hpp"

namespace sr::ipc {
struct GameRing;
}

namespace sr::audio {

enum class Mode { Idle, Processing, VolumeOnly, NoAudio };

struct Options {
    bool processAudio = true;   // false: volume mode, unless the game sink is on
    float glideMs = 600.0f;
    std::wstring restoreFile;   // e.g. <data>\spotify-radio\restore.txt
    ipc::GameRing* gameRing = nullptr;   // the helper only: where the game sink writes (shared memory)
};

bool Start(const Options& o);
void Stop();   // stops threads, restores the app's mute and volume

// Which app to take sound from. pid = main process (media::Track::pid); exeName e.g. L"Spotify.exe".
// Called often (every tick); cheap when unchanged.
void SetSource(std::uint32_t pid, const std::wstring& exeName, bool mediaPlaying);

// Target sound from the game thread. Cheap; any thread. (Not used by the game sink: the game sets the level.)
void SetTarget(const dsp::Params& p);
// The game script calls this every tick. With no heartbeat for 300 ms (pause menu, loading: ticks stop) the
// sound fades out by itself and comes back when ticks resume.
void Heartbeat();

// true: the sound goes to the game (inject.cpp reads the ring), not to the speakers. Cheap; call every tick with
// inject::Installed(). Switching keeps the app lowered, so it is seamless.
void SetGameSink(bool on);
// Game sink mode: how much plays straight out (0..1, the hook gets the rest). The helper raises it on its own while
// the hook stalls. DirectNow: the mix in use (ramped), for the hook's gain.
void SetDirectTarget(float mix);   // < 0: never take over
float DirectNow();

// The plugin only: a mapped view of the game sink ring of its own, valid until CloseGameRing (audio::Stop does not
// end it). nullptr before Start. The hook reads `write`, `feeding` and `data`, and writes `read`.
ipc::GameRing* OpenGameRing();
void CloseGameRing(ipc::GameRing* ring);

Mode CurrentMode();
std::string Status();   // one line for the log

}  // namespace sr::audio
