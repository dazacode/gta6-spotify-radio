// spotify_radio_audio.exe: runs the audio engine (audio.cpp) outside the game and follows the plugin through
// shared memory. Usage: spotify_radio_audio.exe <game pid> <restore file> <process 0|1> <glide ms>
// The game sink ring (shared.hpp) lives in the same mapping; audio.cpp writes it while the plugin asks for it.
// Exits, giving the app its own sound back, when the plugin says quit, when the game process ends (a crash
// included), or when the shared memory goes away.
#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "audio.hpp"
#include "shared.hpp"

namespace {

void PublishStatus(sr::ipc::Shared* s) {
    const std::string st = sr::audio::Status();
    InterlockedIncrement(&s->statusSeq);   // odd: writing
    MemoryBarrier();
    s->mode = static_cast<std::int32_t>(sr::audio::CurrentMode());
    strncpy_s(s->status, st.c_str(), _TRUNCATE);
    MemoryBarrier();
    InterlockedIncrement(&s->statusSeq);   // even: done
}

bool ReadSource(sr::ipc::Shared* s, std::uint32_t& pid, std::wstring& exe, bool& playing) {
    for (int tries = 0; tries < 8; ++tries) {
        const LONG a = s->sourceSeq;
        if (a & 1) { YieldProcessor(); continue; }
        MemoryBarrier();
        wchar_t buf[64];
        std::memcpy(buf, s->exe, sizeof(buf));
        buf[63] = 0;
        const std::uint32_t p = s->pid, pl = s->playing;
        MemoryBarrier();
        if (s->sourceSeq != a) continue;
        pid = p;
        exe = buf;
        playing = pl != 0;
        return true;
    }
    return false;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv || argc < 5) return 2;
    const DWORD gamePid = wcstoul(argv[1], nullptr, 10);
    sr::audio::Options o;
    o.restoreFile = argv[2];
    o.processAudio = wcstol(argv[3], nullptr, 10) != 0;
    o.glideMs = static_cast<float>(wcstol(argv[4], nullptr, 10));

    HANDLE game = OpenProcess(SYNCHRONIZE, FALSE, gamePid);
    wchar_t name[64];
    sr::ipc::MappingName(name, 64, gamePid);
    HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
    if (!game || !map) return 3;
    auto* s = static_cast<sr::ipc::Shared*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sr::ipc::Shared)));
    if (!s || s->magic != sr::ipc::kMagic || s->version != sr::ipc::kVersion) return 3;

    o.gameRing = &s->ring;
    sr::audio::SetGameSink(s->gameSink != 0);
    sr::audio::Start(o);
    LONG lastBeat = s->heartbeat;
    DWORD lastStatus = 0;
    for (;;) {
        if (s->quit || WaitForSingleObject(game, 0) == WAIT_OBJECT_0) break;
        const LONG beat = s->heartbeat;
        if (beat != lastBeat) {
            lastBeat = beat;
            sr::audio::Heartbeat();   // no beats: the engine fades out by itself (pause menu, loading)
        }
        sr::dsp::Params p;
        p.gain = s->gain;
        p.outside = s->outside;
        p.carTone = s->carTone;
        sr::audio::SetTarget(p);
        sr::audio::SetGameSink(s->gameSink != 0);
        sr::audio::SetDirectTarget(s->directTarget);
        s->directNow = sr::audio::DirectNow();
        std::uint32_t pid = 0;
        std::wstring exe;
        bool playing = false;
        if (ReadSource(s, pid, exe, playing)) sr::audio::SetSource(pid, exe, playing);
        const DWORD now = GetTickCount();
        if (now - lastStatus > 250) {
            lastStatus = now;
            PublishStatus(s);
        }
        Sleep(10);
    }
    sr::audio::Stop();   // restores the app's mute and volume
    PublishStatus(s);
    UnmapViewOfFile(s);
    CloseHandle(map);
    CloseHandle(game);
    LocalFree(argv);
    return 0;
}
