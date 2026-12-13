// Spotify through the game's own audio: the wave players the game runs for our station (station.hpp's clone) get
// Spotify's sound written over what they decoded, each mixer tick (256 frames at 48 kHz). Everything after that is
// the game's mixing: car speakers, distance, ducking, the radio volume. Method and addresses from
// c4k3ss/GTA-VI-Spotify-Radio (MIT, see THIRD_PARTY.md).
//
// The sound comes from spotify_radio_audio.exe (the helper, outside the game) through the shared memory ring in
// shared.hpp: the helper captures Spotify (at -80 dB in the Windows mixer, compensated) and writes; the hook reads.
#pragma once
#include <cstdint>
#include <string>

namespace sr::inject {

// Hooks the game's wave player. image: station::Image(); the clone is read live from station::Clone().
bool Start(std::uintptr_t image);
void Stop();

bool Installed();
// Milliseconds since the game last ran a wave player of our station (huge if never): the game plays us.
std::uint64_t MsSinceGamePlayed();
// Output gain on top of the game's own (the panel's volume), 0..1.
void SetGain(float gain);
// Count of blocks written / underruns, and the carrier's headroom, for the log.
std::string Status();

}  // namespace sr::inject
