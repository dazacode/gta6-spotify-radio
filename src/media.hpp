// The media app (Spotify) through Windows' media controls
// (Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager). No Spotify account or API key:
// this is what the Windows volume flyout and the Xbox overlay use.
// Runs on its own thread (COM MTA). Every function here is safe from any thread and never blocks on Windows.
#pragma once
#include <cstdint>
#include <string>

namespace sr::media {

struct Track {
    bool present = false;       // a matching session exists
    bool playing = false;
    std::string app;            // display name: "Spotify" for Spotify.exe (from the app id, without .exe)
    std::string appId;          // SourceAppUserModelId, e.g. "Spotify.exe"
    std::string title, artist, album;   // UTF-8
    std::wstring artPath;       // album art saved to disk (empty: none); a new file name per track
    std::uint64_t serial = 0;   // changes when title/artist/album change
    std::uint32_t pid = 0;      // process id of the app's main process, 0 if unknown (for audio capture)
    // Timeline: durationMs 0 when the app gives none. positionMs was true at sampledAtMs (GetTickCount64);
    // while playing, add the time since.
    std::int64_t positionMs = 0, durationMs = 0;
    std::uint64_t sampledAtMs = 0;
    bool shuffle = false;
    int repeat = 0;              // 0 off, 1 track, 2 list
    bool canShuffle = false, canRepeat = false;

    std::int64_t PositionNow(std::uint64_t nowMs) const {
        std::int64_t p = positionMs + (playing && sampledAtMs ? static_cast<std::int64_t>(nowMs - sampledAtMs) : 0);
        if (durationMs > 0 && p > durationMs) p = durationMs;
        return p < 0 ? 0 : p;
    }
};

// appMatch: case-insensitive substring of SourceAppUserModelId; "*" = Windows' current session.
// artDir: where album art files go (created if missing; old art files there are deleted on Start).
bool Start(const std::string& appMatch, const std::wstring& artDir);
void Stop();

Track Snapshot();

enum class Cmd { Play, Pause, Next, Previous, ToggleShuffle, CycleRepeat };
void Send(Cmd cmd);   // queued; done on the media thread

std::string Status(); // one line for the log: "media: following Spotify.exe (playing)" / "media: no session"

}  // namespace sr::media
