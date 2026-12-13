#include "config.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace sr {
namespace {

std::string Trim(std::string s) {
    auto sp = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!s.empty() && sp(static_cast<unsigned char>(s.back()))) s.pop_back();
    std::size_t i = 0;
    while (i < s.size() && sp(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}
std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
bool ParseBool(const std::string& v, bool& out) {
    const std::string l = Lower(v);
    if (l == "1" || l == "true" || l == "yes" || l == "on") return out = true, true;
    if (l == "0" || l == "false" || l == "no" || l == "off") return out = false, true;
    return false;
}
bool ParseInt(const std::string& v, long long& out) {
    if (v.empty()) return false;
    char* end = nullptr;
    out = std::strtoll(v.c_str(), &end, 0);  // decimal or 0x hex
    return end && *end == '\0';
}
bool ParseFloat(const std::string& v, float& out, float lo, float hi) {
    if (v.empty()) return false;
    char* end = nullptr;
    const float f = std::strtof(v.c_str(), &end);
    if (!end || *end != '\0' || !(f == f)) return false;
    out = std::clamp(f, lo, hi);
    return true;
}

}  // namespace

int ParseSettings(const std::string& text, Settings& s) {
    std::istringstream in(text);
    std::string line, section;
    int known = 0;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = Lower(Trim(line.substr(1, line.size() - 2)));
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = section + "." + Lower(Trim(line.substr(0, eq)));
        std::string v = Trim(line.substr(eq + 1));
        if (const auto sc = v.find(" ;"); sc != std::string::npos) v = Trim(v.substr(0, sc));  // trailing comment
        long long n = 0;
        bool ok = false;
        if (key == "station.name") s.stationName = v, ok = true;
        else if (key == "station.app") ok = !v.empty() && (s.appMatch = Lower(v), true);
        else if (key == "station.off_index") ok = ParseInt(v, n) && (s.offIndex = static_cast<int>(n), true);
        else if (key == "station.pause_when_off") ok = ParseBool(v, s.pauseWhenOff);
        else if (key == "station.show_card") ok = ParseBool(v, s.showCard);
        else if (key == "station.game_station") ok = ParseBool(v, s.gameStation);
        else if (key == "station.album_art") ok = ParseBool(v, s.albumArt);
        else if (key == "station.card_ms") ok = ParseInt(v, n) && n >= 0 && (s.cardMs = static_cast<int>(n), true);
        else if (key == "keys.next") ok = ParseInt(v, n) && n > 0 && n < 256 && (s.keyNext = static_cast<std::uint32_t>(n), true);
        else if (key == "keys.previous") ok = ParseInt(v, n) && n > 0 && n < 256 && (s.keyPrevious = static_cast<std::uint32_t>(n), true);
        else if (key == "keys.card") ok = ParseInt(v, n) && n > 0 && n < 256 && (s.keyCard = static_cast<std::uint32_t>(n), true);
        else if (key == "keys.stop") ok = ParseInt(v, n) && n > 0 && n < 256 && (s.keyStop = static_cast<std::uint32_t>(n), true);
        else if (key == "keys.shuffle") ok = ParseInt(v, n) && n > 0 && n < 256 && (s.keyShuffle = static_cast<std::uint32_t>(n), true);
        else if (key == "keys.repeat") ok = ParseInt(v, n) && n > 0 && n < 256 && (s.keyRepeat = static_cast<std::uint32_t>(n), true);
        else if (key == "keys.volume_down") ok = ParseInt(v, n) && n > 0 && n < 256 && (s.keyVolDown = static_cast<std::uint32_t>(n), true);
        else if (key == "keys.volume_up") ok = ParseInt(v, n) && n > 0 && n < 256 && (s.keyVolUp = static_cast<std::uint32_t>(n), true);
        else if (key == "audio.headphone_tone") ok = ParseFloat(v, s.headphoneTone, 0, 1);
        else if (key == "audio.process") ok = ParseBool(v, s.processAudio);
        else if (key == "audio.volume") ok = ParseFloat(v, s.volume, 0, 1);
        else if (key == "audio.outside_volume") ok = ParseFloat(v, s.outsideVolume, 0, 1);
        else if (key == "audio.hear_distance") ok = ParseFloat(v, s.hearDistance, 1, 200);
        else if (key == "audio.car_tone") ok = ParseFloat(v, s.carTone, 0, 1);
        else if (key == "audio.fade_ms") ok = ParseInt(v, n) && n >= 0 && n <= 10000 && (s.fadeMs = static_cast<int>(n), true);
        else if (key == "debug.log_radio") ok = ParseBool(v, s.logRadio);
        if (ok) ++known;
    }
    return known;
}

std::string DefaultIni() {
    return "; Spotify Radio for GTA VI. Changes apply the next time the game starts.\n"
           "\n"
           "[station]\n"
           "; Car: tune the radio to Off. On foot: switch the phone radio off while a station plays.\n"
           "; Shown on the station card. Empty: the app's own name, like the Xbox overlay (\"Spotify\").\n"
           "name =\n"
           "; The media app to follow: part of its Windows app id. * follows whatever is playing.\n"
           "app = spotify\n"
           "; The radio index that means Radio Off. -1 works it out (any index outside the station list).\n"
           "off_index = -1\n"
           "; Pause the app when you switch to another station or leave the car. 0 lets it play on, muted.\n"
           "pause_when_off = 1\n"
           "show_card = 1\n"
           "; game_station: Spotify as a real station on the radio wheel, played through the game's own audio\n"
           "; (GTA VI Xbox 1.0.2.1). 0, or another game build: the Off slot plays Spotify instead.\n"
           "game_station = 1\n"
           "; album_art: the station's tile on the wheel shows the song's cover.\n"
           "album_art = 1\n"
           "card_ms = 6000\n"
           "\n"
           "[keys]\n"
           "; Windows virtual-key codes. 0xDD = ], 0xDB = [, 0xDC = \\, 0xDE = '\n"
           "; stop: play / pause on the station (on Off without the station: brings it back).\n"
           "; 0xBA = ;  0xBF = /  0xBD = -  0xBB = =\n"
           "next = 0xDD\n"
           "previous = 0xDB\n"
           "card = 0xDC\n"
           "stop = 0xDE\n"
           "shuffle = 0xBA\n"
           "repeat = 0xBF\n"
           "volume_down = 0xBD\n"
           "volume_up = 0xBB\n"
           "\n"
           "[audio]\n"
           "; 1: the app's sound plays through the car (muffled outside it). 0: the app plays as is, only faded.\n"
           "process = 1\n"
           "volume = 0.85\n"
           "outside_volume = 0.55\n"
           "; Metres from the car at which you stop hearing it.\n"
           "hear_distance = 18\n"
           "; 0 = clean, 1 = full car-speaker sound.\n"
           "car_tone = 0.7\n"
           "; The same for the phone radio on foot (headphones).\n"
           "headphone_tone = 0\n"
           "fade_ms = 600\n"
           "\n"
           "[debug]\n"
           "log_radio = 1\n";
}

Settings LoadSettings(const std::wstring& dir) {
    Settings s;
    const std::wstring path = dir + L"\\spotify_radio.ini";
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        std::ofstream o(path, std::ios::binary);
        if (o) o << DefaultIni();
        return s;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    ParseSettings(ss.str(), s);
    return s;
}

}  // namespace sr
