#include "hud.hpp"

#include <windows.h>
#include <psapi.h>

#include <cstdio>
#include <cstring>

namespace sr::hud {
namespace {

// For VODKA's game image cache\images\larp-image-b99f876b74d4a77f.dll (GTA VI Xbox 1.0.2.1), from
// mouselook.rs in VODKA v0.7.0.
constexpr const char* kBuild = "b99f876b74d4a77f";
constexpr std::uintptr_t UI_FRONTEND_ACTIVE = 0x09848c01;
constexpr std::uintptr_t USER_PAUSE = 0x0abbe2e0;
constexpr std::uintptr_t MENU_PAUSE = 0x0abbe2e1;
constexpr std::uintptr_t SYS_PAUSE = 0x07446278;
constexpr std::uintptr_t LOCAL_PLAYER = 0x0ab56e38;
constexpr std::uintptr_t UI_HUD_MGR = 0x0999abd8;
constexpr std::uintptr_t HUD_STD_STATE_VFN = 0x04df8430;

std::uintptr_t g_base = 0;
std::size_t g_size = 0;
std::string g_name;

bool PtrOk(std::uint64_t p) { return p >= 0x10000 && p < 0x00007fffffffffffull && (p & 7) == 0; }

// The component's own visibility, as mouselook.rs's hud_comp_visible reads it. SEH: a table being rebuilt
// can hold a pointer that is gone by the time we read it.
int CompVisible(std::uint64_t comp) {
    __try {
        if (!PtrOk(comp)) return 0;
        const std::uint64_t vtbl = *reinterpret_cast<const std::uint64_t*>(comp);
        if (!PtrOk(vtbl) || *reinterpret_cast<const std::uint64_t*>(vtbl + 0x28) != g_base + HUD_STD_STATE_VFN) return 0;
        if (*reinterpret_cast<const std::uint8_t*>(comp + 0x3a) != 2 || *reinterpret_cast<const std::uint16_t*>(comp + 0x38) != 0)
            return 0;
        const std::uint32_t vis = *reinterpret_cast<const std::uint32_t*>(comp + 0x34);
        return (vis & 2) != 0 || (vis & 1) == 0 ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool Table(std::uint64_t* entries, std::size_t* count) {
    __try {
        const std::uint64_t mgr = *reinterpret_cast<const std::uint64_t*>(g_base + UI_HUD_MGR);
        if (!PtrOk(mgr)) return false;
        *entries = *reinterpret_cast<const std::uint64_t*>(mgr + 0x20);
        *count = *reinterpret_cast<const std::uint16_t*>(mgr + 0x28);
        return *count >= 1 && *count <= 4096 && PtrOk(*entries);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool EntryAt(std::uint64_t entries, std::size_t i, std::uint32_t* hash, std::uint64_t* comp) {
    __try {
        const std::uint64_t e = entries + i * 16;
        *hash = *reinterpret_cast<const std::uint32_t*>(e);
        *comp = *reinterpret_cast<const std::uint64_t*>(e + 8);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool Byte(std::uintptr_t rva, std::uint8_t* out) {
    __try {
        *out = *reinterpret_cast<const std::uint8_t*>(g_base + rva);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

bool Init() {
    g_base = 0;
    HMODULE mods[1024];
    DWORD need = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) return false;
    for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 1024; ++i) {
        char name[MAX_PATH] = {};
        K32GetModuleBaseNameA(GetCurrentProcess(), mods[i], name, MAX_PATH);
        if (_strnicmp(name, "larp-image-", 11) != 0) continue;
        g_name = name;
        if (!std::strstr(name, kBuild)) return false;   // another game build: the addresses would be wrong
        MODULEINFO mi{};
        K32GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof(mi));
        g_base = reinterpret_cast<std::uintptr_t>(mods[i]);
        g_size = mi.SizeOfImage;
        return g_size > UI_HUD_MGR;
    }
    return false;
}

bool Known() { return g_base != 0; }

bool Paused() {
    if (!g_base) return false;
    std::uint8_t a = 0, b = 0, c = 0, d = 0;
    if (!Byte(UI_FRONTEND_ACTIVE, &a) || !Byte(USER_PAUSE, &b) || !Byte(MENU_PAUSE, &c) || !Byte(SYS_PAUSE, &d)) return true;
    return a || b || c || d;
}

int Visible(std::uint32_t hash) {
    if (!g_base) return -1;
    std::uint64_t entries = 0;
    std::size_t count = 0;
    if (!Table(&entries, &count)) return -1;
    std::size_t lo = 0, hi = count;
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        std::uint32_t h = 0;
        std::uint64_t comp = 0;
        if (!EntryAt(entries, mid, &h, &comp)) return -1;
        if (h < hash) lo = mid + 1;
        else if (h > hash) hi = mid;
        else return CompVisible(comp);
    }
    return 0;
}

std::vector<std::uint32_t> VisibleList() {
    std::vector<std::uint32_t> out;
    if (!g_base) return out;
    std::uint64_t entries = 0;
    std::size_t count = 0;
    if (!Table(&entries, &count)) return out;
    for (std::size_t i = 0; i < count; ++i) {
        std::uint32_t h = 0;
        std::uint64_t comp = 0;
        if (EntryAt(entries, i, &h, &comp) && CompVisible(comp)) out.push_back(h);
    }
    return out;
}

std::string Describe() {
    if (g_base) return "hud: reading " + g_name;
    if (!g_name.empty()) return "hud: " + g_name + " is another game build; the radio menu is guessed from the station index";
    return "hud: game image not found; the radio menu is guessed from the station index";
}

}  // namespace sr::hud
