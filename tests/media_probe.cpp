// Manual probe for src/media.cpp: follows Spotify for ~6 s and prints what it sees. Sends no commands.
// Usage: media_probe [artDir]
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include "../src/media.hpp"

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    const std::wstring artDir = argc > 1 ? argv[1] : L".\\media-probe-art";
    const bool ok = sr::media::Start("spotify", artDir);
    std::printf("Start: %s\n", ok ? "ok" : "failed");
    for (int i = 0; i < 12; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        const sr::media::Track t = sr::media::Snapshot();
        std::printf("[%4d ms] present=%d playing=%d app=%s appId=%s pid=%u serial=%llu\n", (i + 1) * 500, t.present,
                    t.playing, t.app.c_str(), t.appId.c_str(), t.pid, static_cast<unsigned long long>(t.serial));
        std::printf("          title=\"%s\" artist=\"%s\" album=\"%s\"\n", t.title.c_str(), t.artist.c_str(),
                    t.album.c_str());
        std::wprintf(L"          art=%ls\n", t.artPath.c_str());
        std::printf("          %s\n", sr::media::Status().c_str());
    }
    const auto t0 = std::chrono::steady_clock::now();
    sr::media::Stop();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("Stop took %lld ms\n", static_cast<long long>(ms));
    sr::media::Stop();   // second call must be a no-op
    std::printf("after Stop: %s\n", sr::media::Status().c_str());
    return 0;
}
