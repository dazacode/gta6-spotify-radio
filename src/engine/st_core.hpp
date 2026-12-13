// Internal to the station engine (station.hpp is the interface). Game layout for GTA VI Xbox build 1.0.2.1, from
// c4k3ss/GTA-VI-Spotify-Radio v0.3.2-rc.3 (MIT, see THIRD_PARTY.md): game.rs, setup.rs, songs.rs, silence.rs, icon.rs,
// probe.rs, dance.rs (signature sites only).
//
// Every read of game memory goes through the SEH-guarded helpers below (a fault gives 0 / false, never a crash), and
// every call into game code through SafeCall.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sr::station::detail {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using uptr = std::uintptr_t;

// ---- game.rs ----
constexpr uptr GLOBAL_RVA = 0xab5cdf8;    // qword: pointer to the radio object R
constexpr uptr VTABLE_RVA = 0x61da110;    // R's vtable
constexpr uptr O_LIST = 0x40;             // station pointer list; the first O_WHEEL entries are the wheel
constexpr uptr O_COUNT = 0x840;           // u32
constexpr uptr O_WHEEL = 0x964;           // u32
constexpr uptr O_CHANGE = 0x978;          // u32 change flag
constexpr uptr O_CUR = 0xF60;             // current station (0 out of a car)
constexpr uptr O_ON = 0x1000;             // u8 radio on
constexpr uptr O_PLAYER_VEH = 0xF90;      // the player's vehicle
constexpr uptr FN_VEH_EMITTER = 0x643e10; // (vehicle, flags (bit 0 = player drives), 0) -> radio emitter
constexpr uptr EM_STATION = 0x1c0;        // emitter -> station
constexpr uptr EM_STATE = 0x38c;          // u32: 2 = playing
constexpr uptr ST_ASSET = 0x360;          // station -> asset record; asset+8 = u32 name hash
constexpr std::size_t LIST_MAX = (O_COUNT - O_LIST) / 8;   // 256 entries fit before the count field

// ---- setup.rs ----
constexpr u32 RC_HASH = 0xF60CF1EA;       // joaat("vip_radio_custom")
constexpr u32 TEMPLATE = 0xa7e557a1;      // VCRR
constexpr u32 NAME_DONOR = 0xFD094486;    // UI table row we repurpose
constexpr u32 VAULT_KEY = 0x6c6e7c4a;     // text key of "The Vault"
constexpr uptr ST_SIZE = 0x670, AS_OFF = 0x700, AS_MAX = 0x400, ST_SLOT = 0x61c;
constexpr uptr O_TAB = 0x8, O_TAB_CNT = 0x10;   // the wheel's UI table {u32 hash, u32 text key, u64 icon key, ..} x 0x18
constexpr uptr ROW_SIZE = 0x18;
constexpr uptr NAME_MAX = 0x100, NAME_OFF = 0xe00;   // label buffer inside the clone page (The Vault method)
constexpr uptr KNOWN_ENTRY = 0x1a404dc7f0;   // larp: The Vault's key table entry; only a verified hint here

// Our own state, kept in the clone page past the label buffer, so a hot reload finds what the last load made.
constexpr uptr CS_MAGIC = 0xF00;          // u64 "VISRCS01"
constexpr uptr CS_TEXT = 0xF08;           // u64 text data page (st_text.cpp)
constexpr uptr CS_NAMEMODE = 0xF10;       // u32 name method decided by an earlier load: 0 none, 1 own key, 2 The Vault
constexpr uptr CS_VAULT_OBJ = 0xF18;      // u64 The Vault's text object (found before)
constexpr uptr CS_VAULT_OLD = 0xF20;      // u64 its original string pointer
constexpr u64 CS_MAGIC_V = 0x3130534352534956ull;   // "VISRCS01"

// ---- songs.rs ----
constexpr uptr FN_TITLE_KEY = 0x4c0bbd0;
constexpr uptr FN_ARTIST_KEY = 0x4c0bd00;
constexpr uptr FN_TEXT_RESOLVE = 0x37580d0;
inline constexpr u8 PRO_KEY[5] = {0x56, 0x48, 0x83, 0xec, 0x50};              // push rsi; sub rsp, 0x50
inline constexpr u8 PRO_RESOLVE[6] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55};    // push r15; push r14; push r13

// ---- silence.rs ----
constexpr uptr FN_CREATE_STREAM = 0x245e150;
inline constexpr u8 PRO_CREATE[6] = {0x41, 0x56, 0x56, 0x57, 0x55, 0x53};     // push r14; push rsi; push rdi; push rbp; push rbx

// ---- dance.rs (signature only) ----
constexpr uptr FN_STREAM_FOR = 0x1775ab0;
constexpr uptr FN_STATION_STREAM = 0x5103000;
inline constexpr uptr DANCE_SITES[10] = {0x1775609, 0x1775912, 0x4330683, 0x20c4bdc, 0x20c4d0c,
                                         0x245db60, 0x433081e, 0x4331a6b, 0x4342ebf, 0x43e2d25};
inline constexpr uptr DANCE_DIRECT[2] = {0xfbbb52, 0x8dc1dd};

// ---- icon.rs / probe.rs ----
constexpr uptr FN_TLS_INIT = 0x55db994;
constexpr uptr G_TLS_INDEX = 0x6e08b2c;
constexpr uptr FN_D3D_DESC = 0xc4b010;
constexpr uptr FN_CREATE = 0x5204e60;
constexpr uptr G_SLOTS = 0x9c3e108;
constexpr uptr FN_LOOKUP = 0x4f66960;
constexpr u64 VAULT_ICON_KEY = 0x718dc4e912037335ull;
constexpr std::size_t ICON_W = 256, ICON_H = 256, PIXELS = ICON_W * ICON_H * 4;

// ---- logging (station.cpp) ----
void Log(const char* fmt, ...);

// ---- memory (st_mem.cpp) ----
inline bool PtrOk(u64 p) { return p >= 0x10000 && p < 0x00007fffffff0000ull; }
bool Readable(uptr a, std::size_t n);             // committed, not guard / no-access (VirtualQuery)
bool ReadMem(uptr a, void* out, std::size_t n);   // SEH-guarded copy
bool WriteMem(uptr a, const void* in, std::size_t n);
bool CopyRpm(uptr a, void* out, std::size_t n);   // ReadProcessMemory: memory that may be freed while we read
u64 Q(uptr a);                                     // 0 on a fault
u32 D(uptr a);
u8 B(uptr a);
bool WQ(uptr a, u64 v);                            // one aligned 8-byte store when a is 8-aligned
bool WD(uptr a, u32 v);
// Calls game code at fn with up to 10 integer arguments; false if it faulted (the fault is swallowed).
bool SafeCall(uptr fn, const u64* args, int n, u64* ret);

// ---- code patching (st_hook.cpp) ----
uptr NearPage(uptr image);                         // one RWX page within rel32 reach of the image, or 0
// Replaces n (<= 16) bytes at site if they equal expect; one atomic store when they fit an aligned qword.
bool PatchCode(uptr site, const u8* expect, const u8* repl, std::size_t n, std::string* why);
struct Detour {
    uptr site = 0;
    u8 orig[16] = {};
    u8 jmp[16] = {};
    std::size_t n = 0;
    uptr tramp = 0;     // displaced prologue + jmp back
    uptr slot = 0;      // the thunk's 8-byte target (our hook; the trampoline after Remove)
    bool on = false;
};
// Detours site (whose first n bytes are whole position-independent instructions) into hook, with code at *at on a
// near page; orig gets the trampoline before the jump goes in.
bool DetourInstall(uptr* at, uptr site, const u8* prologue, std::size_t n, const void* hook,
                   std::atomic<uptr>* orig, Detour* d, std::string* why);
// Restores the prologue (if it still holds our jump) and points the thunk at the trampoline either way.
bool DetourRemove(Detour* d);
std::string Hex(const u8* b, std::size_t n);

// ---- the game (st_game.cpp) ----
struct ImageScan {
    enum Kind { Nothing, Game, Other } kind = Nothing;
    uptr base = 0;
    std::size_t size = 0;
    std::string name;   // module base name only
    int hits = 0, sites = 0;
};
ImageScan ScanModules();
u32 PeTimestamp(uptr base);

uptr RadioObject(uptr image);
u32 StationCount(uptr r);
u32 WheelCount(uptr r);
uptr StationAt(uptr r, std::size_t i);
u32 StationHash(uptr st);
uptr CurrentStation(uptr r);
bool RadioOn(uptr r);
uptr PlayerEmitter(uptr image, uptr r);
uptr PlayerStation(uptr image, uptr r);      // game.rs player_station (emitter state 2, else R+0xF60)
void SetChanged(uptr r);
// The UI table: base and row count (false if not there / implausible).
bool UiTable(uptr r, uptr* tab, std::size_t* n);
uptr FindRow(uptr r, u32 hash);              // our row (or 0)
bool FindInList(uptr r, u32 hash, std::size_t* index, uptr* st);

// Shared engine state (station.cpp).
extern std::atomic<uptr> g_image;
extern std::atomic<std::size_t> g_imageSize;
extern std::atomic<uptr> g_clone;
// The player's radio is tuned to our clone, playing or not (the song-key helpers' own reading: emitter+0x1c0).
bool OursTuned(u32* emState);

// ---- text (st_text.cpp) ----
u32 Joaat(const char* s);
bool TextInstall(uptr image, uptr clone);    // hooks + data page (adopted from the clone page when there)
void TextRemove();                           // prologues back, thunks to the original, waits for in-flight calls
bool TextHooksOn();
bool TextModelKnown();
void TextSetModel(u64 vtable);               // The Vault method: its object's vtable
void TextSetName(const std::string& name);
void TextSetSong(const std::string& title, const std::string& artist);
void TextAnswerName(bool on);
u32 TextNameKey();
u64 TextNameRequests();
u64 TextSongRequestsTuned();
std::string TextStatus();

// ---- silence (st_silence.cpp) ----
bool SilenceInstall(uptr image, uptr clone, bool pass);
void SilenceSetPass(bool pass);
void SilenceBlock();                         // Stop: the stub stays, blocking
std::string SilenceStatus();

// ---- icon (st_icon.cpp) ----
void IconReset(bool albumArt, const std::wstring& dataDir);
bool IconReady(uptr image);                  // the texture slot table exists
int IconInstall(uptr image, uptr r);         // 0 ok; 1/2/8 not there yet; other: failed for good
void IconKeep(uptr image);                   // every 100 ms on the engine thread
void IconCoverTick();                        // engine thread: decodes what SetCover asked for
void IconSetCover(const std::wstring& path); // any thread
void IconRemove(uptr image);                 // Stop (engine thread already gone)
std::string IconStatus();

// ---- WIC (st_wic.cpp); COM must be initialized on the calling thread ----
// A PNG/JPEG/BMP in memory as 256x256 RGBA8 rows (centre square, Fant scaling); opaque forces alpha 255.
bool DecodeSquare(const void* bytes, std::size_t size, bool opaque, std::vector<u8>* out, std::string* why);
bool ReadFileBytes(const std::wstring& path, std::size_t maxSize, std::vector<u8>* out);
void Crop(u32 w, u32 h, u32* sw, u32* sh, u32* x, u32* y);

}  // namespace sr::station::detail
