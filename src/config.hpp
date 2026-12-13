// Settings from spotify_radio.ini (in ScriptHook VI's data folder, spotify-radio\).
// Missing file or keys: the defaults below. Unknown keys are ignored.
#pragma once
#include <cstdint>
#include <string>

namespace sr {

struct Settings {
    // [station]
    std::string stationName = "";          // empty: the media app's own name ("Spotify"), like the Xbox overlay
    std::string appMatch = "spotify";       // media session to follow: substring of its app id, case-insensitive;
                                            // "*" follows whatever Windows calls the current media session
    int offIndex = -1;                      // the radio index that means "Radio Off"; -1 = anything outside
                                            // 0..GET_NUM_UNLOCKED_RADIO_STATIONS()-1
    bool pauseWhenOff = true;               // pause the app when the station is not on; false lets it play on (muted)
                                            // like a real radio that keeps going while you listen to another station
    bool showCard = true;                   // Now Playing toast on tune-in and on each new track
    bool gameStation = true;                // a real station on the game's wheel, through the game's audio
    bool albumArt = true;                   // its wheel tile shows the song's cover (else the Spotify icon)
    int cardMs = 6000;

    // [keys] Windows virtual-key codes (decimal or 0x hex)
    std::uint32_t keyNext = 0xDD;           // ]
    std::uint32_t keyPrevious = 0xDB;       // [
    std::uint32_t keyCard = 0xDC;           // \  shows the card again
    std::uint32_t keyStop = 0xDE;           // '  play / pause on the station; on Off without it: back on
    std::uint32_t keyShuffle = 0xBA;        // ;  shuffle on / off
    std::uint32_t keyRepeat = 0xBF;         // /  repeat: off, list, track
    std::uint32_t keyVolDown = 0xBD;        // -  station volume down
    std::uint32_t keyVolUp = 0xBB;          // =  station volume up

    // [audio]
    bool processAudio = true;               // capture the app's sound and play it through the car (false: the app plays
                                            // as is; the mod only fades its volume)
    float volume = 0.85f;                   // 0..1, the station's level in the car
    float outsideVolume = 0.55f;            // level just outside the car, before distance
    float hearDistance = 18.0f;             // metres from the car where it fades to nothing
    float carTone = 0.7f;                   // 0 = clean, 1 = full car-speaker voicing
    float headphoneTone = 0.0f;             // the same, for the phone radio's headphones on foot
    int fadeMs = 600;

    // [debug]
    bool logRadio = true;                   // log radio index changes (to calibrate offIndex)
};

// Parses ini text into s. Returns the number of keys it understood.
int ParseSettings(const std::string& text, Settings& s);
// Reads <dir>\spotify_radio.ini; writes the defaults there when the file is missing.
Settings LoadSettings(const std::wstring& dir);
std::string DefaultIni();

}  // namespace sr
