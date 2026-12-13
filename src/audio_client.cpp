// The plugin's side of the audio engine: audio.hpp implemented by driving spotify_radio_audio.exe (see shared.hpp).
// The helper ships inside the .asi as a resource and is written next to the mod's settings on first use, so the
// mod stays one file for Keystone to place.
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "audio.hpp"
#include "shared.hpp"

namespace sr::audio {
namespace {

std::mutex g_mu;
HANDLE g_map = nullptr;
ipc::Shared* g_s = nullptr;
HANDLE g_proc = nullptr;
Options g_opts;
std::wstring g_exePath;
std::string g_error;
DWORD g_nextLaunch = 0;
std::uint32_t g_pid = 0;
std::wstring g_exe;
bool g_playing = false;

HMODULE ThisModule() {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ThisModule), &m);
    return m;
}

// Writes the embedded helper to <dir>\spotify_radio_audio_<hash>.exe (once per build) and returns its path.
std::wstring ExtractHelper(const std::wstring& dir) {
    HMODULE m = ThisModule();
    HRSRC r = FindResourceW(m, L"SPOTIFY_RADIO_AUDIO", MAKEINTRESOURCEW(10));
    if (!r) return {};
    HGLOBAL h = LoadResource(m, r);
    const auto* bytes = static_cast<const unsigned char*>(h ? LockResource(h) : nullptr);
    const DWORD size = SizeofResource(m, r);
    if (!bytes || !size) return {};
    std::uint32_t fnv = 2166136261u;
    for (DWORD i = 0; i < size; ++i) fnv = (fnv ^ bytes[i]) * 16777619u;
    wchar_t name[64];
    swprintf_s(name, L"\\spotify_radio_audio_%08x.exe", fnv);
    const std::wstring path = dir + name;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) && fa.nFileSizeLow == size && !fa.nFileSizeHigh)
        return path;
    const std::wstring tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    DWORD wrote = 0;
    const BOOL ok = WriteFile(f, bytes, size, &wrote, nullptr) && wrote == size;
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return {};
    }
    // Older builds' helpers: remove the ones not running.
    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW((dir + L"\\spotify_radio_audio_*.exe").c_str(), &fd);
    if (fh != INVALID_HANDLE_VALUE) {
        do {
            if (_wcsicmp(fd.cFileName, name + 1) != 0) DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
    }
    return path;
}

void WriteSourceLocked() {
    if (!g_s) return;
    InterlockedIncrement(&g_s->sourceSeq);
    MemoryBarrier();
    g_s->pid = g_pid;
    g_s->playing = g_playing ? 1u : 0u;
    wcsncpy_s(g_s->exe, g_exe.c_str(), _TRUNCATE);
    MemoryBarrier();
    InterlockedIncrement(&g_s->sourceSeq);
}

// (Re)starts the helper when it is not running. Called with g_mu held.
void EnsureHelperLocked() {
    if (!g_s || g_exePath.empty()) return;
    if (g_proc && WaitForSingleObject(g_proc, 0) == WAIT_TIMEOUT) return;
    if (g_proc) {
        CloseHandle(g_proc);
        g_proc = nullptr;
    }
    const DWORD now = GetTickCount();
    if (static_cast<LONG>(now - g_nextLaunch) < 0) return;
    g_nextLaunch = now + 3000;   // a helper that keeps dying is retried every 3 s, not every tick
    g_s->quit = 0;
    std::wstring cmd = L"\"" + g_exePath + L"\" " + std::to_wstring(GetCurrentProcessId()) + L" \"" +
                       g_opts.restoreFile + L"\" " + (g_opts.processAudio ? L"1 " : L"0 ") +
                       std::to_wstring(static_cast<int>(g_opts.glideMs));
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(g_exePath.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                       nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        g_proc = pi.hProcess;
        g_error.clear();
    } else {
        g_error = "audio: cannot start the audio helper (error " + std::to_string(GetLastError()) + ")";
    }
}

}  // namespace

bool Start(const Options& o) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_s) return true;
    g_opts = o;
    wchar_t name[64];
    ipc::MappingName(name, 64, GetCurrentProcessId());
    g_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(ipc::Shared), name);
    if (!g_map) return false;
    g_s = static_cast<ipc::Shared*>(MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(ipc::Shared)));
    if (!g_s) {
        CloseHandle(g_map);
        g_map = nullptr;
        return false;
    }
    // A helper left from a hot reload may still hold the old mapping; this one starts clean.
    std::memset(const_cast<ipc::Shared*>(g_s), 0, sizeof(ipc::Shared));
    g_s->magic = ipc::kMagic;
    g_s->version = ipc::kVersion;
    const auto slash = o.restoreFile.find_last_of(L"\\/");
    g_exePath = ExtractHelper(slash == std::wstring::npos ? L"." : o.restoreFile.substr(0, slash));
    if (g_exePath.empty()) g_error = "audio: cannot write the audio helper next to the settings";
    EnsureHelperLocked();
    return !g_exePath.empty();
}

void Stop() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_s) g_s->quit = 1;
    if (g_proc) {
        if (WaitForSingleObject(g_proc, 1500) == WAIT_TIMEOUT) TerminateProcess(g_proc, 1);  // its restore file remains
        CloseHandle(g_proc);
        g_proc = nullptr;
    }
    if (g_s) UnmapViewOfFile(const_cast<ipc::Shared*>(g_s));
    if (g_map) CloseHandle(g_map);
    g_s = nullptr;
    g_map = nullptr;
}

void SetSource(std::uint32_t pid, const std::wstring& exeName, bool mediaPlaying) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_s) return;
    if (pid != g_pid || exeName != g_exe || mediaPlaying != g_playing) {
        g_pid = pid;
        g_exe = exeName;
        g_playing = mediaPlaying;
        WriteSourceLocked();
    }
    if (pid) EnsureHelperLocked();   // only (re)start it when there is something to play
}

void SetTarget(const dsp::Params& p) {
    if (!g_s) return;
    g_s->gain = p.gain;
    g_s->outside = p.outside;
    g_s->carTone = p.carTone;
}

void Heartbeat() {
    if (g_s) InterlockedIncrement(&g_s->heartbeat);
}

void SetDirectTarget(float mix) {
    if (g_s) g_s->directTarget = mix;
}

float DirectNow() { return g_s ? g_s->directNow : 0.0f; }

void SetGameSink(bool on) {
    if (g_s) g_s->gameSink = on ? 1 : 0;
}

ipc::GameRing* OpenGameRing() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_map) return nullptr;
    // A view of its own keeps the section alive after Stop closes the plugin's view and handle.
    auto* view = static_cast<ipc::Shared*>(MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(ipc::Shared)));
    return view ? &view->ring : nullptr;
}

void CloseGameRing(ipc::GameRing* ring) {
    if (!ring) return;
    auto* base = reinterpret_cast<char*>(ring) - offsetof(ipc::Shared, ring);
    UnmapViewOfFile(base);
}

Mode CurrentMode() {
    if (!g_s) return Mode::Idle;
    return static_cast<Mode>(g_s->mode);
}

std::string Status() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_error.empty()) return g_error;
    if (!g_s) return "audio: not started";
    for (int tries = 0; tries < 8; ++tries) {
        const LONG a = g_s->statusSeq;
        if (a & 1) continue;
        MemoryBarrier();
        char buf[256];
        std::memcpy(buf, const_cast<const char*>(g_s->status), sizeof(buf));
        buf[255] = 0;
        MemoryBarrier();
        if (g_s->statusSeq == a) return buf[0] ? std::string(buf) : std::string("audio: starting");
    }
    return "audio: busy";
}

}  // namespace sr::audio
