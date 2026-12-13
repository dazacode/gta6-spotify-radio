// The Spotify station inside the game itself (GTA VI Xbox build 1.0.2.1 under a PC runtime: larp, VODKA):
// a copy of one of the game's stations added to the radio wheel, its own name and the current song on the wheel
// in the game's text, its own icon on the wheel (or the song's album cover), and the guard that keeps the game's
// own music for it in check. Method and addresses from c4k3ss/GTA-VI-Spotify-Radio (MIT, see THIRD_PARTY.md).
//
// Everything is checked against the game build first (by its code) and does nothing on any other build.
// Patches are undone by Stop; the station's memory stays (it is in the game's lists) and the next Start adopts it,
// so a hot reload is seamless.
#pragma once
#include <cstdint>
#include <string>

namespace sr::station {

struct Options {
    std::wstring dataDir;          // the mod's data folder (logs nothing there; icon override may live there)
    std::string name = "Spotify";  // the station's name on the wheel
    bool albumArt = true;          // the wheel tile shows the song's cover (else the Spotify icon)
    void (*log)(const std::string&) = nullptr;   // thread-safe log sink (may be called from any thread)
};

// Starts a background thread: waits (reading only) until the game has its radio up, then installs everything.
// Returns at once. Safe to call again after Stop.
void Start(const Options& o);
// Stops the thread, undoes every code patch (text hooks, guard set to block), restores the icon slot.
void Stop();

bool Installed();                  // the station is on the wheel and its hooks are in
std::uintptr_t Image();            // the game image base (0 until found)
std::uintptr_t Clone();            // our station object (0 until installed)

// The player's own radio (the vehicle's, or on foot the phone's) is tuned to our station and switched on.
bool PlayerTuned();
// The radio list on screen has our station selected (for the player panel); -1 unknown.
int WheelSelected();

// The song shown on the wheel under the station name. Any thread.
void SetSong(const std::string& title, const std::string& artist);
// The wheel tile: a picture file (PNG/JPEG, any size, cropped square) or empty for the Spotify icon. Any thread.
void SetCover(const std::wstring& imagePath);

// The carrier: true lets the game stream music for our station (its wave players then run and inject.cpp writes
// Spotify over them); false keeps the station silent.
void SetCarrier(bool pass);

std::string Status();              // one line for the log

}  // namespace sr::station
