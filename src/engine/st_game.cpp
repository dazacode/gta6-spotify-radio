// The game image, found by its code (lib.rs signature / scan_modules), and the radio object's layout (game.rs).
#include <windows.h>
#include <psapi.h>

#include <cctype>
#include <cstring>

#include "st_core.hpp"

namespace sr::station::detail {
namespace {

struct Site {
    uptr rva;
    u8 bytes[8];
    std::size_t n;
};

bool BytesAt(uptr a, const u8* want, std::size_t n) {
    u8 cur[8];
    return ReadMem(a, cur, n) && std::memcmp(cur, want, n) == 0;
}

// lib.rs signature(): the function entries and call instructions of build 1.0.2.1 that the reference patches.
void Signature(uptr base, std::size_t size, int* hits, int* sites) {
    Site list[4 + 10 + 2];
    std::size_t k = 0;
    auto add = [&](uptr rva, const u8* b, std::size_t n) {
        list[k].rva = rva;
        std::memcpy(list[k].bytes, b, n);
        list[k].n = n;
        ++k;
    };
    add(FN_CREATE_STREAM, PRO_CREATE, sizeof(PRO_CREATE));
    add(FN_TEXT_RESOLVE, PRO_RESOLVE, sizeof(PRO_RESOLVE));
    add(FN_TITLE_KEY, PRO_KEY, sizeof(PRO_KEY));
    add(FN_ARTIST_KEY, PRO_KEY, sizeof(PRO_KEY));
    auto call = [&](uptr rva, uptr target) {
        u8 b[5] = {0xe8};
        const int rel = static_cast<int>(static_cast<long long>(base + target) - static_cast<long long>(base + rva + 5));
        std::memcpy(b + 1, &rel, 4);
        add(rva, b, 5);
    };
    for (uptr s : DANCE_SITES) call(s, FN_STREAM_FOR);
    for (uptr s : DANCE_DIRECT) call(s, FN_STATION_STREAM);
    int h = 0;
    for (std::size_t i = 0; i < k; ++i) {
        const Site& s = list[i];
        if (s.rva + s.n <= size && Readable(base + s.rva, s.n) && BytesAt(base + s.rva, s.bytes, s.n)) ++h;
    }
    *hits = h;
    *sites = static_cast<int>(k);
}

// lib.rs is_game: three quarters of the sites (runtimes and other mods patch a few)
bool IsGame(int hits, int sites) { return hits * 4 >= sites * 3; }

std::string Narrow(const wchar_t* w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(static_cast<std::size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

}  // namespace

ImageScan ScanModules() {
    ImageScan other;
    HMODULE mods[1024];
    DWORD need = 0;
    const HANDLE proc = GetCurrentProcess();
    if (!K32EnumProcessModules(proc, mods, sizeof(mods), &need)) return other;
    const DWORD count = need / sizeof(HMODULE) < 1024 ? need / sizeof(HMODULE) : 1024;
    for (DWORD i = 0; i < count; ++i) {
        // a reference of our own while it is looked at: the module cannot be unloaded under the reads
        HMODULE held = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(mods[i]), &held) ||
            held != mods[i]) {
            if (held) FreeLibrary(held);
            continue;
        }
        MODULEINFO mi{};
        ImageScan r;
        if (K32GetModuleInformation(proc, held, &mi, sizeof(mi)) && mi.SizeOfImage >= 0x1000000) {
            wchar_t name[MAX_PATH] = {};
            K32GetModuleBaseNameW(proc, held, name, MAX_PATH);
            r.base = reinterpret_cast<uptr>(mi.lpBaseOfDll);
            r.size = mi.SizeOfImage;
            r.name = Narrow(name);
            Signature(r.base, r.size, &r.hits, &r.sites);
            std::string lower = r.name;
            for (char& c : lower) c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
            if (IsGame(r.hits, r.sites)) r.kind = ImageScan::Game;
            else if (lower.find("-image-") != std::string::npos) r.kind = ImageScan::Other;
        }
        FreeLibrary(held);
        if (r.kind == ImageScan::Game) return r;
        if (r.kind == ImageScan::Other) other = r;
    }
    return other;
}

u32 PeTimestamp(uptr base) {
    if (!Readable(base, 0x40) || (D(base) & 0xffff) != 0x5a4d) return 0;
    const u32 e = D(base + 0x3c);
    if (e > 0x1000 || !Readable(base + e, 0x18) || D(base + e) != 0x4550) return 0;
    return D(base + e + 8);
}

uptr RadioObject(uptr image) {
    if (!image) return 0;
    const uptr r = Q(image + GLOBAL_RVA);
    if (!PtrOk(r) || (r & 7) != 0) return 0;
    if (Q(r) != image + VTABLE_RVA) return 0;
    return r;
}

u32 StationCount(uptr r) { return D(r + O_COUNT); }
u32 WheelCount(uptr r) { return D(r + O_WHEEL); }
uptr StationAt(uptr r, std::size_t i) { return i < LIST_MAX ? Q(r + O_LIST + 8 * i) : 0; }
uptr CurrentStation(uptr r) { return Q(r + O_CUR); }
bool RadioOn(uptr r) { return B(r + O_ON) == 1; }

u32 StationHash(uptr st) {
    if (!PtrOk(st)) return 0;
    const uptr a = Q(st + ST_ASSET);
    return PtrOk(a) ? D(a + 8) : 0;
}

uptr PlayerEmitter(uptr image, uptr r) {
    const uptr veh = Q(r + O_PLAYER_VEH);
    if (!PtrOk(veh)) return 0;
    const u64 args[3] = {veh, 1, 0};
    u64 em = 0;
    if (!SafeCall(image + FN_VEH_EMITTER, args, 3, &em)) return 0;
    return PtrOk(em) ? static_cast<uptr>(em) : 0;
}

uptr PlayerStation(uptr image, uptr r) {
    const uptr em = PlayerEmitter(image, r);
    if (em) return D(em + EM_STATE) == 2 ? Q(em + EM_STATION) : 0;
    return CurrentStation(r);
}

void SetChanged(uptr r) { WD(r + O_CHANGE, 0x00010001); }

bool UiTable(uptr r, uptr* tab, std::size_t* n) {
    *tab = Q(r + O_TAB);
    *n = D(r + O_TAB_CNT) & 0xffff;
    return PtrOk(*tab) && *n > 0 && *n <= 4096 && Readable(*tab, *n * ROW_SIZE);
}

uptr FindRow(uptr r, u32 hash) {
    uptr tab = 0;
    std::size_t n = 0;
    if (!UiTable(r, &tab, &n)) return 0;
    for (std::size_t i = 0; i < n; ++i)
        if (D(tab + i * ROW_SIZE) == hash) return tab + i * ROW_SIZE;
    return 0;
}

bool FindInList(uptr r, u32 hash, std::size_t* index, uptr* st) {
    std::size_t n = StationCount(r);
    if (n > LIST_MAX) n = LIST_MAX;
    for (std::size_t i = 0; i < n; ++i) {
        const uptr s = StationAt(r, i);
        if (PtrOk(s) && StationHash(s) == hash) {
            *index = i;
            *st = s;
            return true;
        }
    }
    return false;
}

bool OursTuned(u32* emState) {
    const uptr image = g_image.load(std::memory_order_relaxed);
    const uptr clone = g_clone.load(std::memory_order_relaxed);
    if (!image || !clone) return false;
    const uptr r = RadioObject(image);
    if (!r) return false;
    const uptr em = PlayerEmitter(image, r);
    if (!em) return CurrentStation(r) == clone;
    const bool ours = Q(em + EM_STATION) == clone;
    if (ours && emState) *emState = D(em + EM_STATE);
    return ours;
}

}  // namespace sr::station::detail
