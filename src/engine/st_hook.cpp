// Code patching (hook.rs): a page within rel32 reach of the game image, verified-bytes patches written as one atomic
// store where they fit an aligned qword, and detours: site -> `jmp rel32` -> thunk `jmp [slot]` -> our hook, and the
// original through a trampoline of the displaced prologue. No stack frame of ours is live while game code runs that
// we did not call ourselves. Remove points the thunk's slot at the trampoline, so even a thread that took the jump just
// before the prologue went back ends in the game's own code, never in this DLL after it is unloaded.
#include <windows.h>

#include <cstdio>
#include <cstring>

#include "st_core.hpp"

namespace sr::station::detail {

std::string Hex(const u8* b, std::size_t n) {
    std::string s;
    char t[4];
    for (std::size_t i = 0; i < n; ++i) {
        std::snprintf(t, sizeof(t), i ? " %02x" : "%02x", b[i]);
        s += t;
    }
    return s;
}

uptr NearPage(uptr image) {
    uptr a = image;
    MEMORY_BASIC_INFORMATION m{};
    while (a < image + 0x70000000) {
        if (VirtualQuery(reinterpret_cast<const void*>(a), &m, sizeof(m)) == 0) return 0;
        const uptr b = reinterpret_cast<uptr>(m.BaseAddress);
        if (m.State == MEM_FREE && m.RegionSize >= 0x20000) {
            const uptr want = (b + 0xffff) & ~static_cast<uptr>(0xffff);
            void* p = VirtualAlloc(reinterpret_cast<void*>(want), 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) return reinterpret_cast<uptr>(p);
        }
        a = b + m.RegionSize;
    }
    return 0;
}

namespace {

// The qword at q (8-aligned, writable now) from `before` to `after`, in one store; false if it changed meanwhile or
// faulted.
bool Cas64(uptr q, u64 before, u64 after) {
    __try {
        return InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(q), static_cast<LONG64>(after),
                                            static_cast<LONG64>(before)) == static_cast<LONG64>(before);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool FitsRel32(uptr from, uptr to) {
    const long long d = static_cast<long long>(to) - static_cast<long long>(from);
    return d >= INT32_MIN && d <= INT32_MAX;
}

}  // namespace

bool PatchCode(uptr site, const u8* expect, const u8* repl, std::size_t n, std::string* why) {
    u8 cur[16];
    if (n == 0 || n > sizeof(cur)) {
        if (why) *why = "bad patch length";
        return false;
    }
    if (!ReadMem(site, cur, n)) {
        if (why) *why = "code not readable";
        return false;
    }
    if (std::memcmp(cur, repl, n) == 0) return true;
    if (std::memcmp(cur, expect, n) != 0) {
        if (why) *why = "unexpected bytes " + Hex(cur, n);
        return false;
    }
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(site), n, PAGE_EXECUTE_READWRITE, &old)) {
        if (why) *why = "VirtualProtect failed";
        return false;
    }
    bool ok = false;
    const uptr q = site & ~static_cast<uptr>(7);
    if (site + n <= q + 8) {
        // one aligned store: a thread running this code sees either the old bytes or the new, never a mix
        u64 before = 0;
        if (ReadMem(q, &before, 8)) {
            u8 bytes[8];
            std::memcpy(bytes, &before, 8);
            if (std::memcmp(bytes + (site - q), expect, n) == 0) {
                std::memcpy(bytes + (site - q), repl, n);
                u64 after = 0;
                std::memcpy(&after, bytes, 8);
                ok = Cas64(q, before, after);
            }
        }
        if (!ok && why) *why = "code changed while patching";
    } else {
        ok = WriteMem(site, repl, n);
        if (!ok && why) *why = "write faulted";
    }
    DWORD tmp = 0;
    VirtualProtect(reinterpret_cast<void*>(site), n, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), n);
    return ok;
}

bool DetourInstall(uptr* at, uptr site, const u8* prologue, std::size_t n, const void* hook,
                   std::atomic<uptr>* orig, Detour* d, std::string* why) {
    if (n < 5 || n > 14) {
        if (why) *why = "bad prologue length";
        return false;
    }
    // trampoline: the displaced prologue, then jmp [rip+0] back to site+n
    const uptr tramp = *at;
    u8 c[32] = {};
    std::memcpy(c, prologue, n);
    std::size_t len = n;
    const u8 jmpAbs[6] = {0xff, 0x25, 0, 0, 0, 0};
    std::memcpy(c + len, jmpAbs, 6);
    len += 6;
    const u64 back = site + n;
    std::memcpy(c + len, &back, 8);
    len += 8;
    std::memcpy(reinterpret_cast<void*>(tramp), c, len);
    // thunk (16-aligned): jmp [rip+2]; int3 int3; then the 8-aligned target slot
    const uptr thunk = tramp + ((len + 15) & ~static_cast<std::size_t>(15));
    u8 t[16] = {0xff, 0x25, 0x02, 0x00, 0x00, 0x00, 0xcc, 0xcc};
    const u64 target = reinterpret_cast<uptr>(hook);
    std::memcpy(t + 8, &target, 8);
    std::memcpy(reinterpret_cast<void*>(thunk), t, sizeof(t));
    *at = thunk + sizeof(t);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(tramp), *at - tramp);
    if (!FitsRel32(site + 5, thunk)) {
        if (why) *why = "thunk out of rel32 reach";
        return false;
    }
    // the hook calls the original through orig: set before the jump goes in
    orig->store(tramp, std::memory_order_seq_cst);
    d->site = site;
    d->n = n;
    d->tramp = tramp;
    d->slot = thunk + 8;
    std::memcpy(d->orig, prologue, n);
    std::memset(d->jmp, 0x90, sizeof(d->jmp));
    d->jmp[0] = 0xe9;
    const int rel = static_cast<int>(static_cast<long long>(thunk) - static_cast<long long>(site + 5));
    std::memcpy(d->jmp + 1, &rel, 4);
    if (!PatchCode(site, prologue, d->jmp, n, why)) return false;
    d->on = true;
    return true;
}

bool DetourRemove(Detour* d) {
    if (!d->on) return true;
    d->on = false;
    // first the thunk: from now on anything that still jumps there runs the game's original
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(d->slot), static_cast<LONG64>(d->tramp));
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(d->slot - 8), 16);
    u8 cur[16];
    if (!ReadMem(d->site, cur, d->n)) return false;
    if (std::memcmp(cur, d->jmp, d->n) != 0) {
        Log("hook at image+%llx changed by someone else (%s); left as it is, our thunk now runs the original",
            static_cast<unsigned long long>(d->site - g_image.load()), Hex(cur, d->n).c_str());
        return false;
    }
    std::string why;
    if (!PatchCode(d->site, d->jmp, d->orig, d->n, &why)) {
        Log("hook restore at image+%llx FAILED (%s); our thunk runs the original",
            static_cast<unsigned long long>(d->site - g_image.load()), why.c_str());
        return false;
    }
    return true;
}

}  // namespace sr::station::detail
