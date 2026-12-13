// What the station draws: the Spotify tile beside the radio list, the station's name block where the game names
// its stations, the player panel under it while the radio list is open, and a Now Playing toast for new songs.
// Script fiber only (draw calls run on the game thread).
#pragma once
#include <cstdint>
#include <string>

#include "media.hpp"

namespace sr::ui {

struct Keys {   // labels for the key hints
    std::string prev, playPause, next, shuffle, repeat, volDown, volUp;
};

struct Frame {
    bool menuOpen = false;     // the game's radio list shows
    bool selected = false;     // our station is the one tuned
    bool realStation = false;  // the station is on the game's wheel (the game draws its tile and name)
    const media::Track* track = nullptr;
    float volume = 0.85f;      // 0..1
    std::string stationName;
};

// Writes the images out of the plugin's resources into dataDir\ui and loads them.
void Init(const std::wstring& dataDir, const Keys& keys);
// At unload: waits for the cover colour reader.
void Shutdown();
// A new song: shows the toast (outside the radio list).
void NowPlaying(const media::Track& t);

// A control key was pressed: the panel pulses that control (a short tap) and hides the key hints.
enum class Control { Previous, PlayPause, Next, Shuffle, Repeat, VolumeDown, VolumeUp };
inline constexpr int kControlCount = 7;
void Pressed(Control c);
void Draw(const Frame& f);

}  // namespace sr::ui
