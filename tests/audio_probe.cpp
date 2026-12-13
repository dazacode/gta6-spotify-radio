// Console check of the audio engine outside the game.
// Usage: audio_probe <pid> <exeName> <seconds> [restoreFile|-] [volume]   ("volume": VolumeOnly mode)
// Start, SetSource(pid, exe, playing), Heartbeat + SetTarget(gain 0.5) every 10 ms, Status every 500 ms, Stop.
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "audio.hpp"

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: audio_probe <pid> <exeName> <seconds> [restoreFile]\n");
        return 2;
    }
    const auto pid = static_cast<std::uint32_t>(std::wcstoul(argv[1], nullptr, 10));
    const std::wstring exe = argv[2];
    const double seconds = std::wcstod(argv[3], nullptr);

    sr::audio::Options o;
    o.glideMs = 300.0f;
    if (argc > 5 && std::wstring(argv[5]) == L"volume") o.processAudio = false;
    if (argc > 4 && std::wstring(argv[4]) != L"-") {
        o.restoreFile = argv[4];
    } else {
        wchar_t tmp[MAX_PATH] = L"";
        GetTempPathW(MAX_PATH, tmp);
        o.restoreFile = std::wstring(tmp) + L"audio_probe_restore.txt";
    }
    std::printf("restore file: %ls (exists at start: %s)\n", o.restoreFile.c_str(),
                GetFileAttributesW(o.restoreFile.c_str()) != INVALID_FILE_ATTRIBUTES ? "yes" : "no");
    if (!sr::audio::Start(o)) {
        std::printf("Start failed\n");
        return 3;
    }
    sr::audio::SetSource(pid, exe, true);
    sr::dsp::Params p;
    p.gain = 0.5f;
    p.outside = 0.0f;
    p.carTone = 0.7f;
    const ULONGLONG t0 = GetTickCount64();
    ULONGLONG nextPrint = t0;
    while (GetTickCount64() - t0 < static_cast<ULONGLONG>(seconds * 1000.0)) {
        sr::audio::Heartbeat();
        sr::audio::SetTarget(p);
        if (GetTickCount64() >= nextPrint) {
            nextPrint += 500;
            std::printf("%6.1f s  mode %d  %s\n", (GetTickCount64() - t0) / 1000.0,
                        static_cast<int>(sr::audio::CurrentMode()), sr::audio::Status().c_str());
            std::fflush(stdout);
        }
        Sleep(10);
    }
    const ULONGLONG s0 = GetTickCount64();
    sr::audio::Stop();
    std::printf("Stop took %llu ms; %s\n", GetTickCount64() - s0, sr::audio::Status().c_str());
    sr::audio::Stop();   // twice is fine
    std::printf("restore file after Stop: %s\n",
                GetFileAttributesW(o.restoreFile.c_str()) != INVALID_FILE_ATTRIBUTES ? "exists" : "gone");
    return 0;
}
