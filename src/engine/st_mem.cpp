// SEH-guarded access to game memory and game code (see st_core.hpp). No C++ objects with destructors in here:
// __try needs plain frames.
#include <windows.h>

#include <cstring>

#include "st_core.hpp"

namespace sr::station::detail {

bool Readable(uptr a, std::size_t n) {
    if (!PtrOk(a) || n == 0) return false;
    MEMORY_BASIC_INFORMATION m{};
    uptr at = a;
    const uptr end = a + n;
    while (at < end) {
        if (VirtualQuery(reinterpret_cast<const void*>(at), &m, sizeof(m)) == 0) return false;
        if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
        at = reinterpret_cast<uptr>(m.BaseAddress) + m.RegionSize;
    }
    return true;
}

bool ReadMem(uptr a, void* out, std::size_t n) {
    if (!PtrOk(a)) return false;
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(a), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool WriteMem(uptr a, const void* in, std::size_t n) {
    if (!PtrOk(a)) return false;
    __try {
        std::memcpy(reinterpret_cast<void*>(a), in, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CopyRpm(uptr a, void* out, std::size_t n) {
    if (!PtrOk(a)) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(a), out, n, &got) && got == n;
}

u64 Q(uptr a) {
    if (!PtrOk(a)) return 0;
    __try {
        return *reinterpret_cast<const volatile u64*>(a);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

u32 D(uptr a) {
    if (!PtrOk(a)) return 0;
    __try {
        return *reinterpret_cast<const volatile u32*>(a);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

u8 B(uptr a) {
    if (!PtrOk(a)) return 0;
    __try {
        return *reinterpret_cast<const volatile u8*>(a);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool WQ(uptr a, u64 v) {
    if (!PtrOk(a)) return false;
    __try {
        *reinterpret_cast<volatile u64*>(a) = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool WD(uptr a, u32 v) {
    if (!PtrOk(a)) return false;
    __try {
        *reinterpret_cast<volatile u32*>(a) = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

namespace {
using F0 = u64 (*)();
using F1 = u64 (*)(u64);
using F2 = u64 (*)(u64, u64);
using F3 = u64 (*)(u64, u64, u64);
using F4 = u64 (*)(u64, u64, u64, u64);
using F10 = u64 (*)(u64, u64, u64, u64, u64, u64, u64, u64, u64, u64);
}  // namespace

bool SafeCall(uptr fn, const u64* a, int n, u64* ret) {
    if (!PtrOk(fn)) return false;
    u64 r = 0;
    __try {
        switch (n) {
            case 0: r = reinterpret_cast<F0>(fn)(); break;
            case 1: r = reinterpret_cast<F1>(fn)(a[0]); break;
            case 2: r = reinterpret_cast<F2>(fn)(a[0], a[1]); break;
            case 3: r = reinterpret_cast<F3>(fn)(a[0], a[1], a[2]); break;
            case 4: r = reinterpret_cast<F4>(fn)(a[0], a[1], a[2], a[3]); break;
            case 10: r = reinterpret_cast<F10>(fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9]); break;
            default: return false;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (ret) *ret = r;
    return true;
}

}  // namespace sr::station::detail
