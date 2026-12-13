// Spotify Radio: Spotify on this PC as a station on GTA VI's radio wheel.
//
// On the game build the engine knows (engine/: GTA VI Xbox 1.0.2.1), it is a real station: on the wheel with its
// own tile and the song in the game's text, played through the game's own audio (car speakers, distance, the radio
// volume). Elsewhere, the fallback below: the "Radio Off" slot plays Spotify, as if it came from the car.
//
// The game has no native to add a station or switch one off, but it tells which station is tuned. So:
//   in a car with a radio, tuned to Off   -> on air: the app plays (and is resumed), through the car's speakers
//   get out, radio was on air             -> still on air, muffled, fading with distance from the car
//   another station, walk away, new car   -> off: fade out, then pause the app
// Pause menu and loading stop the script ticks; audio.cpp fades out on its own then.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include <shvi/natives_full.hpp>
#include <shvi/platform.h>
#include <shvi/shvi.hpp>

#include "audio.hpp"
#include "config.hpp"
#include "engine/inject.hpp"
#include "engine/station.hpp"
#include "romanize.hpp"
#include "hud.hpp"
#include "player_ui.hpp"
#include "media.hpp"

namespace {
namespace N = shvi::nativedb;
using Clock = std::chrono::steady_clock;

sr::Settings g_cfg;
std::wstring g_dataDir;
std::atomic<std::uint32_t> g_keyNext{0}, g_keyPrev{0}, g_keyCard{0}, g_keyStop{0}, g_keyShuffle{0}, g_keyRepeat{0},
    g_keyVolDown{0}, g_keyVolUp{0};
bool g_live = false;   // media + audio started (not in the simulator)

void Log(const std::string& s) {
    if (shvi::api()) shvi::api()->log(("spotify-radio: " + s).c_str());
}

// From other threads (the station engine): queued, written by the script loop.
std::mutex g_logMu;
std::deque<std::string> g_logQueue;
void LogAny(const std::string& s) {
    std::lock_guard<std::mutex> lock(g_logMu);
    if (g_logQueue.size() < 256) g_logQueue.push_back(s);
}
void FlushLogs() {
    std::deque<std::string> q;
    {
        std::lock_guard<std::mutex> lock(g_logMu);
        q.swap(g_logQueue);
    }
    for (const auto& s : q) Log(s);
}

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// The game's text markup uses ~; a song title must not open a tag.
std::string Clean(const std::string& raw, std::size_t max) {
    // Spotify hands some titles over HTML-escaped ("Major Lazer &amp; Tory Lanez").
    std::string s;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        static const struct { const char* from; char to; } kEnt[] = {
            {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&#39;", '\''}, {"&apos;", '\''}};
        bool done = false;
        for (const auto& e : kEnt) {
            const std::size_t n = std::strlen(e.from);
            if (raw.compare(i, n, e.from) == 0) {
                s.push_back(e.to);
                i += n - 1;
                done = true;
                break;
            }
        }
        if (!done) s.push_back(raw[i]);
    }
    std::string o;
    for (char c : s) {
        if (c == '~' || c == '\r' || c == '\n') c = ' ';
        o.push_back(c);
    }
    if (o.size() > max) {
        o.resize(max);
        while (!o.empty() && (static_cast<unsigned char>(o.back()) & 0xC0) == 0x80) o.pop_back();  // whole UTF-8 chars
        if (!o.empty()) o.pop_back();
        o += "...";
    }
    return o;
}

// "Spotify.exe" from the app id; the Microsoft Store Spotify too.
std::wstring ExeFromAppId(const std::string& appId) {
    std::string l = appId;
    for (char& c : l) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (l.size() > 4 && l.ends_with(".exe")) {
        const auto slash = appId.find_last_of("\\/");
        return Widen(slash == std::string::npos ? appId : appId.substr(slash + 1));
    }
    if (l.find("spotify") != std::string::npos) return L"Spotify.exe";
    return {};
}

std::string StationName(const sr::media::Track& t) {
    if (!g_cfg.stationName.empty()) return g_cfg.stationName;
    return (t.app.empty() ? std::string("Spotify") : t.app) + " Radio";
}

void OnKey(std::uint32_t vk, int down, void*) {
    if (!down) return;
    if (vk == g_cfg.keyNext) g_keyNext.fetch_add(1);
    else if (vk == g_cfg.keyPrevious) g_keyPrev.fetch_add(1);
    else if (vk == g_cfg.keyCard) g_keyCard.fetch_add(1);
    else if (vk == g_cfg.keyStop) g_keyStop.fetch_add(1);
    else if (vk == g_cfg.keyShuffle) g_keyShuffle.fetch_add(1);
    else if (vk == g_cfg.keyRepeat) g_keyRepeat.fetch_add(1);
    else if (vk == g_cfg.keyVolDown) g_keyVolDown.fetch_add(1);
    else if (vk == g_cfg.keyVolUp) g_keyVolUp.fetch_add(1);
}

std::string KeyLabel(std::uint32_t vk) {
    switch (vk) {
        case 0xBA: return ";";
        case 0xBB: return "=";
        case 0xBC: return ",";
        case 0xBD: return "-";
        case 0xBE: return ".";
        case 0xBF: return "/";
        case 0xC0: return "`";
        case 0xDB: return "[";
        case 0xDC: return "\\";
        case 0xDD: return "]";
        case 0xDE: return "'";
        case 0x20: return "Space";
        default: break;
    }
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) return std::string(1, static_cast<char>(vk));
    if (vk >= 0x70 && vk <= 0x87) return "F" + std::to_string(vk - 0x6F);
    char b[8];
    std::snprintf(b, sizeof(b), "%02X", vk);
    return b;
}

float Dist(const N::Vec3& a, const N::Vec3& b) {
    const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

void ScriptMain() {
    const char* need[] = {"PLAYER_PED_ID", "IS_PED_IN_ANY_VEHICLE", "DOES_PLAYER_VEH_HAVE_RADIO",
                          "GET_PLAYER_RADIO_STATION_INDEX", "GET_NUM_UNLOCKED_RADIO_STATIONS", "GET_PLAYERS_LAST_VEHICLE",
                          "GET_ENTITY_COORDS", "DOES_ENTITY_EXIST"};
    for (const char* n : need) {
        if (!shvi::native_exists(n)) {
            Log(std::string("this game build has no ") + n + "; the station stays off");
            for (;;) shvi::wait(1000);
        }
    }
    const bool haveRetune = shvi::native_exists("IS_RADIO_RETUNING");
    const bool haveDead = shvi::native_exists("IS_PED_DEAD_OR_DYING");
    const bool haveFaded = shvi::native_exists("IS_SCREEN_FADED_OUT");
    const bool haveEntDead = shvi::native_exists("IS_ENTITY_DEAD");

    sr::hud::Init();
    Log(sr::hud::Describe());
    sr::ui::Init(g_dataDir, {KeyLabel(g_cfg.keyPrevious), KeyLabel(g_cfg.keyStop), KeyLabel(g_cfg.keyNext),
                             KeyLabel(g_cfg.keyShuffle), KeyLabel(g_cfg.keyRepeat), KeyLabel(g_cfg.keyVolDown),
                             KeyLabel(g_cfg.keyVolUp)});
    Clock::time_point lastIdxChange{}, lastHudScan{};
    std::vector<std::uint32_t> lastHud;
    bool lastMenu = false;
    int lastIdx = -999, lastCount = -999;
    bool onAir = false, wasOnAir = false;          // tuned to Off in a car with a radio (or just outside it)
    bool outside = false;                          // on foot near the car it plays in
    bool headphones = false;                       // the phone radio, on foot
    bool stopped = false;                          // the stop key: Off is plain silence until the next switch-off
    shvi_entity_ref airCar{};                      // the car the station plays in
    Clock::time_point offSince{}, pausePending{};
    bool wePlayed = false;                         // we resumed the app; we may pause it again
    bool playWanted = false;                       // on air, waiting for the app to resume
    std::uint64_t lastSerial = 0;
    Clock::time_point lastSource{}, lastStatus{};
    std::string lastAudioStatus, lastMediaStatus, lastStationStatus, lastInjectStatus;
    // The real station (engine/): the player's own radio on it, kept while the game keeps playing it.
    bool own = false, lastPaused = false;
    Clock::time_point otherSince{}, silentSince{}, lastInjectTry{}, lastInjectLog{};
    std::string songTitle, songArtist;
    std::wstring coverPath;

    for (;;) {
        const auto now = Clock::now();
        FlushLogs();
        if (g_live) sr::audio::Heartbeat();
        // The real station: its audio hook goes in once the station is on the wheel.
        const bool realStation = g_live && g_cfg.gameStation && sr::station::Installed();
        if (realStation && !sr::inject::Installed() && now - lastInjectTry > std::chrono::seconds(2)) {
            lastInjectTry = now;
            if (sr::inject::Start(sr::station::Image())) Log("audio through the game: " + sr::inject::Status());
        }
        // The pause menu (and map, frontend) stops the game's audio, so through the game the station would go
        // quiet. It is the Spotify app playing, not the game: while paused, the helper plays it straight out.
        const bool paused = realStation && sr::hud::Paused();
        if (g_cfg.logRadio && paused != lastPaused) Log(paused ? "game paused: Spotify plays on directly" : "game resumed: Spotify back through the game");
        lastPaused = paused;
        const bool gameSink = realStation && sr::inject::Installed();

        const shvi_entity_ref ped = N::PLAYER::PLAYER_PED_ID();
        const bool dead = haveDead && N::PED::IS_PED_DEAD_OR_DYING(ped, true);
        const bool faded = haveFaded && N::CAM::IS_SCREEN_FADED_OUT();
        const bool inVeh = !dead && N::PED::IS_PED_IN_ANY_VEHICLE(ped, false, false, false);
        const bool hasRadio = inVeh && N::AUDIO::DOES_PLAYER_VEH_HAVE_RADIO();
        const int idx = N::AUDIO::GET_PLAYER_RADIO_STATION_INDEX();
        const int count = N::AUDIO::GET_NUM_UNLOCKED_RADIO_STATIONS();
        const bool retuning = haveRetune && N::AUDIO::IS_RADIO_RETUNING();
        if (g_cfg.logRadio && (idx != lastIdx || count != lastCount)) {
            char b[160];
            std::snprintf(b, sizeof(b), "radio index %d of %d stations (in vehicle %d, has radio %d)", idx, count, inVeh, hasRadio);
            Log(b);
        }
        if (idx != lastIdx) lastIdxChange = now;
        // The radio list shows: the game's quick select HUD (this build), else a guess from the station index moving.
        const int quick = sr::hud::Visible(sr::hud::kQuickSelect);
        const bool menuOpen = quick >= 0 ? quick == 1 && !sr::hud::Paused()
                                         : retuning || now - lastIdxChange < std::chrono::seconds(3);
        if (g_cfg.logRadio && menuOpen != lastMenu) Log(menuOpen ? "radio list open" : "radio list closed");
        lastMenu = menuOpen;
        if (g_cfg.logRadio && sr::hud::Known() && now - lastHudScan > std::chrono::milliseconds(300)) {
            // Which HUD components come and go, to find the radio list's own.
            lastHudScan = now;
            auto vis = sr::hud::VisibleList();
            if (!lastHud.empty() && vis != lastHud && vis.size() < 200) {
                std::string on, off;
                char b[16];
                for (auto h : vis)
                    if (!std::binary_search(lastHud.begin(), lastHud.end(), h)) on += (std::snprintf(b, sizeof(b), " %08x", h), b);
                for (auto h : lastHud)
                    if (!std::binary_search(vis.begin(), vis.end(), h)) off += (std::snprintf(b, sizeof(b), " %08x", h), b);
                Log("hud shown:" + (on.empty() ? std::string(" -") : on) + "; hidden:" + (off.empty() ? std::string(" -") : off));
            }
            lastHud = std::move(vis);
        }
        auto isOff = [&](int i) { return g_cfg.offIndex >= 0 ? i == g_cfg.offIndex : (i < 0 || i >= count || i == 255); };
        const bool tunedOff = isOff(idx);
        const bool turnedOff = lastIdx != -999 && !isOff(lastIdx) && tunedOff;   // the player switched a station off
        lastIdx = idx;
        lastCount = count;
        if (!tunedOff && !retuning) stopped = false;   // picking a station re-arms the Off slot

        // --- where the station is ---
        bool tuned = false;
        if (realStation) {
            // The player's radio (car or phone) on our station is on air. After that it stays on air while the
            // game keeps playing it (car left running, cutscene), until the player's radio has been on another
            // station for 3 s or the game has played it no more for 3 s.
            tuned = sr::station::PlayerTuned();
            const bool gamePlays = sr::inject::MsSinceGamePlayed() < 600;
            const bool elsewhere = !tuned && !tunedOff;
            if (!elsewhere || paused) otherSince = {};
            else if (otherSince == Clock::time_point{}) otherSince = now;
            if (gamePlays || tuned || paused) silentSince = {};   // paused: the game plays nothing, still on air
            else if (silentSince == Clock::time_point{}) silentSince = now;
            if (tuned) own = true;
            else if (own && ((otherSince != Clock::time_point{} && now - otherSince > std::chrono::seconds(3)) ||
                             (silentSince != Clock::time_point{} && now - silentSince > std::chrono::seconds(3))))
                own = false;
        }

        // Car: Off on the car radio. Headphones: on foot (or a vehicle without a radio), the phone radio's
        // Turn Off while a station plays; the game starts with the radio off, so only switching it off counts.
        // Outside: got out of the car while it played; it keeps playing in the car.
        const N::Vec3 me = N::ENTITY::GET_ENTITY_COORDS(ped, true);
        float dist = 0;
        if (realStation) {
            onAir = own && !stopped;
            outside = headphones = false;
        } else if (hasRadio) {
            if (!retuning) onAir = tunedOff && !stopped;   // hold through the wheel's spin
            outside = headphones = false;
            if (onAir) airCar = N::PLAYER::GET_PLAYERS_LAST_VEHICLE();
        } else {
            if (onAir && !outside && !headphones) outside = true;   // just got out of the car
            if (!tunedOff && !retuning) {
                onAir = outside = headphones = false;               // the phone radio plays a game station
            } else if (turnedOff && !retuning && !stopped) {
                onAir = headphones = true;
                outside = false;
            }
            if (onAir && outside) {
                // The car keeps playing. Off once it's gone, wrecked or out of earshot.
                const bool exists = N::ENTITY::DOES_ENTITY_EXIST(airCar) && !(haveEntDead && N::ENTITY::IS_ENTITY_DEAD(airCar));
                dist = exists ? Dist(me, N::ENTITY::GET_ENTITY_COORDS(airCar, false)) : 1e9f;
                if (dist > g_cfg.hearDistance * 1.5f) onAir = outside = false;
            }
        }
        if (const auto n = g_keyStop.exchange(0); n) {   // ' : Off is silence again, until the next switch-off
            sr::ui::Pressed(sr::ui::Control::PlayPause);
            if (onAir) {
                // Play / pause the app; the station stays on.
                if (g_live) {
                    const bool playing = sr::media::Snapshot().playing;
                    sr::media::Send(playing ? sr::media::Cmd::Pause : sr::media::Cmd::Play);
                    if (!playing) wePlayed = true;
                }
            } else if (!realStation && tunedOff && (stopped || !inVeh)) {
                stopped = false;
                onAir = true;
                headphones = !hasRadio;
                outside = false;
                if (hasRadio) airCar = N::PLAYER::GET_PLAYERS_LAST_VEHICLE();
            }
        }
        if (dead) onAir = outside = headphones = false;

        // --- the app follows the station ---
        sr::media::Track t = g_live ? sr::media::Snapshot() : sr::media::Track{};
        t.title = Clean(t.title, 120);
        t.artist = Clean(t.artist, 120);
        t.album = Clean(t.album, 120);
        if (realStation) {
            // The game's font has no Japanese, Korean, Cyrillic...: the wheel gets them in Latin letters (the
            // panel draws the real text). Cached; the IME's kanji readings arrive a moment later and update it.
            const std::string ctx = t.title + t.artist + t.album;
            const std::string wt = sr::romanize::Latin(t.title, ctx), wa = sr::romanize::Latin(t.artist, ctx);
            if (wt != songTitle || wa != songArtist) {
                songTitle = wt;
                songArtist = wa;
                sr::station::SetSong(songTitle, songArtist);
                if (g_cfg.logRadio && (wt != t.title || wa != t.artist)) Log("wheel text in Latin: \"" + wt + "\" by \"" + wa + "\"");
            }
            const std::wstring cover = g_cfg.albumArt ? t.artPath : std::wstring();
            if (cover != coverPath) {
                coverPath = cover;
                sr::station::SetCover(coverPath);
            }
        }
        if (onAir && !wasOnAir) {
            Log("on air" + std::string(g_live ? ": " + sr::media::Status() : ""));
            pausePending = {};
            playWanted = true;   // resumed below once the app is found (it may not be yet, right after loading)
            sr::ui::NowPlaying(t);
            lastSerial = t.serial;
        } else if (!onAir && wasOnAir) {
            Log("off air");
            offSince = now;
            // Through the game, Spotify stays lowered and playing a moment (coming back is instant), then pauses.
            const int delay = gameSink ? 3000 : g_cfg.fadeMs + 100;
            if (g_cfg.pauseWhenOff && wePlayed) pausePending = now + std::chrono::milliseconds(delay);
        }
        wasOnAir = onAir;
        if (!onAir) playWanted = false;
        if (playWanted && g_live && t.present) {
            playWanted = false;
            if (!t.playing) sr::media::Send(sr::media::Cmd::Play);
            wePlayed = true;   // also when it was already playing: the station going off pauses it
            if (t.serial != lastSerial) sr::ui::NowPlaying(t);
            lastSerial = t.serial;
        }
        if (pausePending != Clock::time_point{} && now >= pausePending) {
            pausePending = {};
            if (g_live && sr::media::Snapshot().playing) sr::media::Send(sr::media::Cmd::Pause);
            wePlayed = false;
        }

        if (onAir && !outside && t.serial != lastSerial && !t.title.empty()) {
            sr::ui::NowPlaying(t);   // a new song, like the radio's track info
            lastSerial = t.serial;
        }
        if (const auto n = g_keyCard.exchange(0); n && onAir) sr::ui::NowPlaying(t);
        if (const auto n = g_keyShuffle.exchange(0); n && onAir && g_live) { sr::media::Send(sr::media::Cmd::ToggleShuffle); sr::ui::Pressed(sr::ui::Control::Shuffle); }
        if (const auto n = g_keyRepeat.exchange(0); n && onAir && g_live) { sr::media::Send(sr::media::Cmd::CycleRepeat); sr::ui::Pressed(sr::ui::Control::Repeat); }
        if (const auto n = g_keyVolDown.exchange(0); n && (onAir || menuOpen)) { g_cfg.volume = std::fmax(0.0f, g_cfg.volume - 0.05f * n); sr::ui::Pressed(sr::ui::Control::VolumeDown); }
        if (const auto n = g_keyVolUp.exchange(0); n && (onAir || menuOpen)) { g_cfg.volume = std::fmin(1.0f, g_cfg.volume + 0.05f * n); sr::ui::Pressed(sr::ui::Control::VolumeUp); }
        if (const auto n = g_keyNext.exchange(0); n && onAir && g_live) { sr::media::Send(sr::media::Cmd::Next); sr::ui::Pressed(sr::ui::Control::Next); }
        if (const auto n = g_keyPrev.exchange(0); n && onAir && g_live) { sr::media::Send(sr::media::Cmd::Previous); sr::ui::Pressed(sr::ui::Control::Previous); }
        {
            sr::ui::Frame f;
            f.menuOpen = menuOpen && !dead;
            f.selected = realStation ? tuned : onAir;
            f.realStation = realStation;
            f.track = &t;
            f.volume = g_cfg.volume;
            f.stationName = realStation ? (g_cfg.stationName.empty() ? std::string("Spotify") : g_cfg.stationName)
                                        : StationName(t);
            sr::ui::Draw(f);
        }

        // --- the sound ---
        sr::dsp::Params p;
        p.carTone = g_cfg.carTone;
        if (onAir && paused) {
            // straight out while the game is paused: plain, at the panel's volume
            p.gain = g_cfg.volume;
            p.outside = 0.0f;
            p.carTone = g_cfg.headphoneTone;
        } else if (onAir && !faded) {
            if (outside) {
                const float closeness = std::fmax(0.0f, 1.0f - dist / g_cfg.hearDistance);
                p.gain = g_cfg.outsideVolume * std::pow(closeness, 1.5f);
                p.outside = 1.0f;
            } else {
                p.gain = g_cfg.volume;
                p.outside = 0.0f;
                if (headphones) p.carTone = g_cfg.headphoneTone;   // straight into the ears, no car speakers
            }
        }
        if (g_live) {
            // Through the game: the game does the car, distance and volume; ours is the panel's volume on top.
            // Seamless: the game plays it; our own output fades in over its gaps (pause menu, loading, hitches)
            // and hands back when it plays again. Same music, same volume, a 120 ms crossfade.
            sr::audio::SetGameSink(gameSink);
            if (gameSink) {
                // only while the player's own radio is on us: elsewhere the game rightly plays none of it
                sr::audio::SetDirectTarget(!onAir || !(tuned || paused) ? -1.0f : paused ? 1.0f : 0.0f);
                sr::inject::SetGain(g_cfg.volume * (1.0f - sr::audio::DirectNow()));
                const bool wasOn = p.gain > 0.0f;
                p = sr::dsp::Params{};
                if (wasOn) {
                    p.gain = g_cfg.volume;
                    p.carTone = inVeh ? g_cfg.carTone : g_cfg.headphoneTone;
                }
            }
            sr::audio::SetTarget(p);
            // The capture follows the app only while the station is on (or fading out, or kept playing muted):
            // otherwise the app is the player's own business and stays untouched.
            const bool keepSource = onAir || pausePending != Clock::time_point{} || !g_cfg.pauseWhenOff && wePlayed ||
                                    now - offSince < std::chrono::milliseconds(g_cfg.fadeMs + 300);
            if (now - lastSource > std::chrono::milliseconds(250)) {
                lastSource = now;
                if (keepSource && t.present) sr::audio::SetSource(t.pid, ExeFromAppId(t.appId), t.playing);
                else sr::audio::SetSource(0, L"", false);
            }
            if (now - lastStatus > std::chrono::seconds(2)) {
                lastStatus = now;
                const std::string a = sr::audio::Status(), m = sr::media::Status();
                if (a != lastAudioStatus) Log(lastAudioStatus = a);
                if (m != lastMediaStatus) Log(lastMediaStatus = m);
                if (g_cfg.gameStation) {
                    const std::string st = sr::station::Status(), in = sr::inject::Status();
                    if (st != lastStationStatus) Log(lastStationStatus = st);
                    // Its counters move all the time: every 30 s, and when it starts playing for us.
                    const bool firstHits = lastInjectStatus.find("hits 0,") != std::string::npos && in.find("hits 0,") == std::string::npos;
                    if (realStation && (firstHits || now - lastInjectLog > std::chrono::seconds(30))) {
                        lastInjectLog = now;
                        Log(lastInjectStatus = in);
                    }
                }
            }
        }
        shvi::wait(0);
    }
}

void ScriptEntry(void*) { ScriptMain(); }

}  // namespace

extern "C" SHVI_PLUGIN_EXPORT int shvi_plugin_load(const shvi_api* a) {
    if (!shvi_api_compatible(a)) return SHVI_E_ABI_MISMATCH;
    shvi::api() = a;

    char buf[MAX_PATH * 2] = {};
    shvi_mod_data_dir(buf, sizeof(buf));
    g_dataDir = Widen(buf) + L"spotify-radio";
    CreateDirectoryW(g_dataDir.c_str(), nullptr);
    g_cfg = sr::LoadSettings(g_dataDir);

    // The simulator has no Windows media or sound to drive; it only checks the script runs.
    const char* game = a->game_name ? a->game_name() : "";
    g_live = !(game && std::string(game).find("sim") != std::string::npos);
    Log(std::string("loaded (game '") + (game ? game : "") + "', " + (g_live ? "live" : "simulator") + ")");

    if (g_live) {
        sr::media::Start(g_cfg.appMatch, g_dataDir + L"\\art");
        sr::audio::Options o;
        o.processAudio = g_cfg.processAudio;
        o.glideMs = static_cast<float>(g_cfg.fadeMs);
        o.restoreFile = g_dataDir + L"\\restore.txt";
        sr::audio::Start(o);
        if (g_cfg.gameStation) {
            sr::station::Options so;
            so.dataDir = g_dataDir;
            so.name = g_cfg.stationName.empty() ? "Spotify" : g_cfg.stationName;
            so.albumArt = g_cfg.albumArt;
            so.log = &LogAny;
            sr::station::Start(so);
        }
    }
    int rc = a->keyboard_register(&OnKey, nullptr);
    if (rc != SHVI_OK) return rc;
    return a->script_register(SHVI_THIS_MODULE, ScriptEntry, nullptr);
}

extern "C" SHVI_PLUGIN_EXPORT void shvi_plugin_unload() {
    sr::ui::Shutdown();
    sr::romanize::Stop();
    if (!g_live) return;
    sr::inject::Stop();    // the game's audio hook out first, then the station's patches
    sr::station::Stop();
    sr::audio::Stop();     // gives the app back its own sound
    FlushLogs();
    sr::media::Stop();
}
