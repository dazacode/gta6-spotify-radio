// Follows the media app (Spotify) through Windows' media controls. See media.hpp.
//
// One worker thread (COM MTA) owns every WinRT object. It polls the session manager (re-pick every 1 s,
// playback state and media properties every ~300 ms), runs queued commands as soon as they arrive, saves album
// art to disk and finds the app's main process id. Other threads only touch the mutex-guarded copies below.
// Every async call waits with a timeout on the worker, so Stop() never waits on a hung app for long.
#include "media.hpp"

#include <windows.h>
#include <tlhelp32.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>

namespace sr::media {
namespace {

namespace wmc = winrt::Windows::Media::Control;
namespace wss = winrt::Windows::Storage::Streams;
namespace wf = winrt::Windows::Foundation;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto kPollInterval = 300ms;
constexpr auto kPickInterval = 1s;
constexpr auto kPidInterval = 3s;
constexpr auto kArtRetryFor = 10s;          // Spotify often sends the thumbnail a moment after the title
constexpr auto kAsyncTimeout = 800ms;       // per WinRT call; keeps Stop() within ~1 s
constexpr std::uint64_t kMaxArtBytes = 16ull * 1024 * 1024;

// ---- shared state (guarded by g_mx) ----
std::mutex g_mx;
std::condition_variable g_cv;
std::thread g_thread;
std::atomic<bool> g_stop{false};
bool g_running = false;
std::vector<Cmd> g_cmds;
Track g_track;
std::string g_note;       // why there is no session, when there is none
std::string g_match;      // appMatch as given
std::wstring g_artDir;

// ---- helpers ----
std::string Lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

bool EndsWithI(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && Lower(s.substr(s.size() - suffix.size())) == Lower(suffix);
}

// "Spotify.exe" -> "Spotify"; "C:\x\Foo.exe" -> "Foo"; "Pub.App_hash!Spotify" -> "Spotify".
std::string DisplayName(const std::string& appId) {
    std::string s = appId;
    const auto slash = s.find_last_of("\\/");
    if (slash != std::string::npos) s = s.substr(slash + 1);
    const auto bang = s.find_last_of('!');
    if (bang != std::string::npos && bang + 1 < s.size()) s = s.substr(bang + 1);
    if (EndsWithI(s, ".exe")) s.resize(s.size() - 4);
    return s;
}

// The executable whose main process plays the app's sound, or empty if unknown.
std::wstring ExeName(const std::string& appId) {
    if (EndsWithI(appId, ".exe")) {
        std::string s = appId;
        const auto slash = s.find_last_of("\\/");
        if (slash != std::string::npos) s = s.substr(slash + 1);
        return std::wstring(winrt::to_hstring(s));
    }
    if (Lower(appId).find("spotify") != std::string::npos) return L"Spotify.exe";  // Microsoft Store Spotify
    return {};
}

// The process with this exe name whose parent is not also this exe (the main process). 0 if none.
std::uint32_t FindMainPid(const std::wstring& exe) {
    if (exe.empty()) return 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    struct P { DWORD pid, parent; };
    std::vector<P> found;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exe.c_str()) == 0) found.push_back({pe.th32ProcessID, pe.th32ParentProcessID});
            pe.dwSize = sizeof(pe);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    std::set<DWORD> pids;
    for (const P& p : found) pids.insert(p.pid);
    for (const P& p : found)
        if (!pids.count(p.parent)) return p.pid;
    return 0;
}

// Waits for an async operation on the worker (MTA) with a timeout. nullopt on timeout or error.
template <typename Op>
auto Await(const Op& op) -> std::optional<decltype(op.GetResults())> {
    try {
        const auto status = op.wait_for(std::chrono::duration_cast<wf::TimeSpan>(kAsyncTimeout));
        if (status == wf::AsyncStatus::Completed) return op.GetResults();
        if (status == wf::AsyncStatus::Started) op.Cancel();
    } catch (const winrt::hresult_error&) {
    } catch (...) {
    }
    return std::nullopt;
}

void DeleteFileQuiet(const std::wstring& path) {
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    DeleteFileW(path.c_str());
}

void DeleteOldArt(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\art_*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileQuiet(dir + L"\\" + fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

bool CreateDirs(const std::wstring& dir) {
    if (dir.empty()) return false;
    const DWORD a = GetFileAttributesW(dir.c_str());
    if (a != INVALID_FILE_ATTRIBUTES) return (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const auto sep = dir.find_last_of(L"\\/");
    if (sep != std::wstring::npos && sep > 0 && dir[sep - 1] != L':') CreateDirs(dir.substr(0, sep));
    return CreateDirectoryW(dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}

std::wstring ArtExt(const std::string& contentType, const std::vector<std::uint8_t>& b) {
    const std::string ct = Lower(contentType);
    if (ct.find("png") != std::string::npos) return L"png";
    if (ct.find("bmp") != std::string::npos) return L"bmp";
    if (ct.find("jpeg") != std::string::npos || ct.find("jpg") != std::string::npos) return L"jpg";
    if (b.size() >= 4 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') return L"png";
    if (b.size() >= 2 && b[0] == 'B' && b[1] == 'M') return L"bmp";
    return L"jpg";
}

bool WriteWhole(const std::wstring& path, const std::vector<std::uint8_t>& bytes) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    size_t off = 0;
    bool ok = true;
    while (off < bytes.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - off, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(f, bytes.data() + off, chunk, &written, nullptr) || written == 0) { ok = false; break; }
        off += written;
    }
    CloseHandle(f);
    if (!ok) DeleteFileQuiet(path);
    return ok;
}

// ---- worker ----
struct Worker {
    std::string match;        // lower case
    std::wstring artDir;

    std::optional<wmc::GlobalSystemMediaTransportControlsSessionManager> mgr;
    std::optional<wmc::GlobalSystemMediaTransportControlsSession> session;
    Clock::time_point lastPick{}, lastPid{}, lastMgrTry{};

    std::string appId;
    std::wstring exe;
    std::uint32_t pid = 0;
    bool playing = false;
    std::int64_t positionMs = 0, durationMs = 0;
    std::uint64_t sampledAtMs = 0;
    bool shuffle = false, canShuffle = false, canRepeat = false;
    int repeat = 0;
    std::string title, artist, album;
    std::uint64_t serial = 0;
    std::wstring artPath;
    bool artDone = true;
    Clock::time_point artSince{};
    std::deque<std::wstring> artFiles;    // written files, oldest first; current one last
    std::string note = "starting";

    bool Stopping() const { return g_stop.load(std::memory_order_relaxed); }

    void Publish() {
        std::lock_guard lk(g_mx);
        g_track.present = session.has_value();
        g_track.playing = session && playing;
        g_track.appId = session ? appId : std::string{};
        g_track.app = session ? DisplayName(appId) : std::string{};
        g_track.title = title;
        g_track.artist = artist;
        g_track.album = album;
        g_track.artPath = artPath;
        g_track.serial = serial;
        g_track.pid = pid;
        g_track.positionMs = positionMs;
        g_track.durationMs = durationMs;
        g_track.sampledAtMs = sampledAtMs;
        g_track.shuffle = shuffle;
        g_track.repeat = repeat;
        g_track.canShuffle = canShuffle;
        g_track.canRepeat = canRepeat;
        g_note = note;
    }

    void EnsureManager() {
        if (mgr) return;
        const auto now = Clock::now();
        if (lastMgrTry != Clock::time_point{} && now - lastMgrTry < 2s) return;
        lastMgrTry = now;
        try {
            if (auto m = Await(wmc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync())) mgr = *m;
            else note = "Windows media controls did not answer";
        } catch (const winrt::hresult_error& e) {
            note = "Windows media controls unavailable: " + winrt::to_string(e.message());
        } catch (...) {
            note = "Windows media controls unavailable";
        }
    }

    void Pick() {
        lastPick = Clock::now();
        std::optional<wmc::GlobalSystemMediaTransportControlsSession> found;
        try {
            if (match == "*") {
                if (auto s = mgr->GetCurrentSession()) found = s;
            } else {
                for (const auto& s : mgr->GetSessions()) {
                    if (Lower(winrt::to_string(s.SourceAppUserModelId())).find(match) != std::string::npos) {
                        found = s;
                        break;
                    }
                }
            }
        } catch (const winrt::hresult_error&) {
            found.reset();
        } catch (...) {
            found.reset();
        }
        std::string newId;
        if (found) {
            try {
                newId = winrt::to_string(found->SourceAppUserModelId());
            } catch (...) {
                found.reset();
            }
        }
        session = found;
        if (!session) {
            note = match == "*" ? "no current session" : "no session matching \"" + matchText + "\"";
            if (!appId.empty() || !title.empty() || !artist.empty() || !album.empty()) {
                appId.clear();
                SetTrack({}, {}, {});
            }
            playing = false;
            return;
        }
        note.clear();
        if (newId != appId) {
            appId = newId;
            exe = ExeName(appId);
            pid = FindMainPid(exe);
            lastPid = Clock::now();
        }
    }

    void SetTrack(std::string t, std::string ar, std::string al) {
        if (t == title && ar == artist && al == album) return;
        title = std::move(t);
        artist = std::move(ar);
        album = std::move(al);
        ++serial;
        artPath.clear();
        artDone = title.empty() && artist.empty() && album.empty();
        artSince = Clock::now();
    }

    void Poll() {
        try {
            const auto info = session->GetPlaybackInfo();
            playing = info && info.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
            if (info) {
                const auto c = info.Controls();
                canShuffle = c.IsShuffleEnabled();
                canRepeat = c.IsRepeatEnabled();
                if (auto sh = info.IsShuffleActive()) shuffle = sh.Value();
                if (auto rp = info.AutoRepeatMode()) {
                    using M = winrt::Windows::Media::MediaPlaybackAutoRepeatMode;
                    repeat = rp.Value() == M::Track ? 1 : rp.Value() == M::List ? 2 : 0;
                }
            }
        } catch (...) {
            playing = false;
        }
        try {
            // The app updates its timeline every few seconds; LastUpdatedTime says when this position was true.
            const auto tl = session->GetTimelineProperties();
            using namespace std::chrono;
            const auto ms = [](winrt::Windows::Foundation::TimeSpan t) { return duration_cast<milliseconds>(t).count(); };
            durationMs = ms(tl.EndTime() - tl.StartTime());
            std::int64_t pos = ms(tl.Position() - tl.StartTime());
            const std::uint64_t now = GetTickCount64();
            const auto updated = winrt::clock::to_sys(tl.LastUpdatedTime());
            const auto age = duration_cast<milliseconds>(system_clock::now() - updated).count();
            // Our clock from here: the sample as of now (age only counts while playing; capped so a stale stamp
            // from a paused app does not run the bar off).
            if (playing && age > 0 && age < 60 * 60 * 1000) pos += age;
            positionMs = pos;
            sampledAtMs = now;
        } catch (...) {
            durationMs = 0;
        }
        if (Stopping()) return;
        auto props = Await(session->TryGetMediaPropertiesAsync());
        if (!props || !*props) return;
        try {
            SetTrack(winrt::to_string(props->Title()), winrt::to_string(props->Artist()),
                     winrt::to_string(props->AlbumTitle()));
        } catch (...) {
            return;
        }
        if (!artDone && !Stopping()) {
            if (Clock::now() - artSince > kArtRetryFor) {
                artDone = true;
                return;
            }
            try {
                if (auto thumb = props->Thumbnail()) SaveArt(thumb);
            } catch (...) {
            }
        }
    }

    void SaveArt(const wss::IRandomAccessStreamReference& thumb) {
        auto opened = Await(thumb.OpenReadAsync());
        if (!opened || !*opened) return;
        const auto stream = *opened;
        std::vector<std::uint8_t> bytes;
        std::string contentType;
        try {
            contentType = winrt::to_string(stream.ContentType());
            const std::uint64_t size = stream.Size();
            if (size == 0 || size > kMaxArtBytes) return;
            bytes.reserve(static_cast<size_t>(size));
            stream.Seek(0);
            while (bytes.size() < size && !Stopping()) {
                const auto want = static_cast<std::uint32_t>(std::min<std::uint64_t>(size - bytes.size(), 1u << 20));
                wss::Buffer buf(want);
                auto got = Await(stream.ReadAsync(buf, want, wss::InputStreamOptions::None));
                if (!got || !*got || got->Length() == 0) break;
                bytes.insert(bytes.end(), got->data(), got->data() + got->Length());
            }
            stream.Close();
            if (bytes.size() != size) return;
        } catch (...) {
            return;
        }
        const std::wstring base = artDir + L"\\art_" + std::to_wstring(serial);
        const std::wstring tmp = base + L".tmp";
        const std::wstring dest = base + L"." + ArtExt(contentType, bytes);
        if (!WriteWhole(tmp, bytes)) return;
        if (!MoveFileExW(tmp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileQuiet(tmp);
            return;
        }
        artPath = dest;
        artDone = true;
        artFiles.push_back(dest);
        PruneArt();
    }

    // Keep the current file and the previous two; a file a reader still holds open is retried later.
    void PruneArt() {
        while (artFiles.size() > 3) {
            DeleteFileQuiet(artFiles.front());
            if (GetFileAttributesW(artFiles.front().c_str()) != INVALID_FILE_ATTRIBUTES) break;
            artFiles.pop_front();
        }
    }

    void RunCommands() {
        std::vector<Cmd> cmds;
        {
            std::lock_guard lk(g_mx);
            cmds.swap(g_cmds);
        }
        if (!session) return;
        for (Cmd c : cmds) {
            if (Stopping()) return;
            try {
                switch (c) {
                    case Cmd::Play: Await(session->TryPlayAsync()); break;
                    case Cmd::Pause: Await(session->TryPauseAsync()); break;
                    case Cmd::Next: Await(session->TrySkipNextAsync()); break;
                    case Cmd::Previous: Await(session->TrySkipPreviousAsync()); break;
                    case Cmd::ToggleShuffle: Await(session->TryChangeShuffleActiveAsync(!shuffle)); break;
                    case Cmd::CycleRepeat: {
                        using M = winrt::Windows::Media::MediaPlaybackAutoRepeatMode;
                        // Spotify's own order: off -> list -> track -> off.
                        Await(session->TryChangeAutoRepeatModeAsync(repeat == 0 ? M::List : repeat == 2 ? M::Track : M::None));
                        break;
                    }
                }
            } catch (...) {
            }
        }
    }

    void Step() {
        EnsureManager();
        if (!mgr) {
            session.reset();
            return;
        }
        const auto now = Clock::now();
        if (!session || now - lastPick >= kPickInterval) Pick();
        if (!session) return;
        RunCommands();
        if (Stopping()) return;
        Poll();
        if (now - lastPid >= kPidInterval) {
            lastPid = now;
            pid = FindMainPid(exe);
        }
    }

    void Run() {
        while (!Stopping()) {
            try {
                Step();
            } catch (const winrt::hresult_error& e) {
                note = "media error: " + winrt::to_string(e.message());
                session.reset();
            } catch (...) {
                note = "media error";
                session.reset();
            }
            try {
                Publish();
            } catch (...) {
            }
            std::unique_lock lk(g_mx);
            g_cv.wait_for(lk, kPollInterval, [] { return g_stop.load() || !g_cmds.empty(); });
        }
        session.reset();
        mgr.reset();
    }

    std::string matchText;   // appMatch as given, for the note
};

void ThreadMain(std::string match, std::wstring artDir) {
    bool apartment = false;
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        apartment = true;
    } catch (...) {
        // Already initialised as MTA by someone else is fine; an STA here would make .get()/wait_for assert.
    }
    try {
        Worker w;
        w.matchText = match;
        w.match = Lower(match);
        w.artDir = std::move(artDir);
        w.Run();
    } catch (...) {
    }
    try {
        std::lock_guard lk(g_mx);
        g_track = Track{};
        g_note = "stopped";
    } catch (...) {
    }
    if (apartment) winrt::uninit_apartment();
}

}  // namespace

bool Start(const std::string& appMatch, const std::wstring& artDir) {
    Stop();
    std::wstring dir = artDir;
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    if (!dir.empty() && CreateDirs(dir)) DeleteOldArt(dir);
    try {
        std::lock_guard lk(g_mx);
        g_track = Track{};
        g_cmds.clear();
        g_note = "starting";
        g_match = appMatch.empty() ? std::string("*") : appMatch;
        g_artDir = dir;
        g_stop = false;
        g_thread = std::thread(ThreadMain, g_match, dir);
        g_running = true;
        return true;
    } catch (...) {
        g_running = false;
        return false;
    }
}

void Stop() {
    std::thread t;
    {
        std::lock_guard lk(g_mx);
        if (!g_thread.joinable()) return;
        g_stop = true;
        t = std::move(g_thread);
        g_running = false;
    }
    g_cv.notify_all();
    if (t.get_id() == std::this_thread::get_id()) {
        t.detach();
        return;
    }
    t.join();
}

Track Snapshot() {
    std::lock_guard lk(g_mx);
    return g_track;
}

void Send(Cmd cmd) {
    try {
        std::lock_guard lk(g_mx);
        if (!g_running) return;
        if (g_cmds.size() < 16) g_cmds.push_back(cmd);
    } catch (...) {
        return;
    }
    g_cv.notify_all();
}

std::string Status() {
    try {
        std::lock_guard lk(g_mx);
        if (!g_running) return "media: not started";
        const Track& t = g_track;
        if (!t.present) return "media: " + (g_note.empty() ? std::string("no session") : g_note);
        std::string s = "media: following " + t.appId + (t.playing ? " (playing)" : " (not playing)");
        if (!t.title.empty()) s += " \"" + t.title + "\"";
        if (!t.artist.empty()) s += " by " + t.artist;
        if (t.pid) s += ", pid " + std::to_string(t.pid);
        else s += ", pid unknown";
        if (!t.artPath.empty()) s += ", art saved";
        return s;
    } catch (...) {
        return "media: status unavailable";
    }
}

}  // namespace sr::media
