// The music guard (silence.rs): station::create_stream (image+0x245e150, `(station, request) -> stream or 0`) returns
// 0 for our clone, so the game never streams one of its own songs for it, unless the carrier is on (SetCarrier(true):
// the guard's compare then holds 1, which no station is, and every create passes; inject.cpp overwrites the sound).
// Every caller ignores or checks a null result (see silence.rs).
//
// The guard is a self-contained machine-code stub in its own page (no call into this DLL), so it stays when the DLL
// unloads (set to block) and the next load adopts it by its magic: no gap in which the clone gets a song of the game.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <vector>

#include "st_core.hpp"

namespace sr::station::detail {
namespace {

constexpr u64 MAGIC = 0x31304c4953524956ull;   // "VIRSIL01" (the reference's: its stub is adopted as well)
constexpr uptr D_MAGIC = 0x00, D_CLONE = 0x08, D_KEEP = 0x10, D_CONT = 0x18, D_BLOCKED = 0x20, D_PASSED = 0x28,
               D_LAST = 0x30, CODE = 0x40;

std::atomic<uptr> g_guard{0};
std::atomic<uptr> g_guardClone{0};
std::atomic<bool> g_pass{false};

// cmp rcx,[clone]; jne tramp; mov rax,[keep]; cmp [rsp],rax; je pass; mov rax,[rsp]; mov [last],rax;
// lock inc [blocked]; xor eax,eax; ret; pass: lock inc [passed]; tramp: <prologue>; jmp [cont]
// rsp never moves before the displaced prologue: a stack walk anywhere in it sees a leaf call.
std::vector<u8> BuildStub(uptr page) {
    const uptr c = page + CODE;
    std::vector<u8> b;
    auto rip = [&](std::initializer_list<u8> op, uptr target) {
        b.insert(b.end(), op);
        const uptr next = c + b.size() + 4;
        const int rel = static_cast<int>(static_cast<long long>(target) - static_cast<long long>(next));
        const u8* p = reinterpret_cast<const u8*>(&rel);
        b.insert(b.end(), p, p + 4);
    };
    rip({0x48, 0x3b, 0x0d}, page + D_CLONE);             // cmp rcx, [rip+clone]
    b.insert(b.end(), {0x75, 0});                         // jne tramp
    const std::size_t jneAt = b.size() - 1;
    rip({0x48, 0x8b, 0x05}, page + D_KEEP);               // mov rax, [rip+keep]
    b.insert(b.end(), {0x48, 0x39, 0x04, 0x24});          // cmp [rsp], rax
    b.insert(b.end(), {0x74, 0});                         // je pass
    const std::size_t jeAt = b.size() - 1;
    b.insert(b.end(), {0x48, 0x8b, 0x04, 0x24});          // mov rax, [rsp]
    rip({0x48, 0x89, 0x05}, page + D_LAST);               // mov [rip+last], rax
    rip({0xf0, 0x48, 0xff, 0x05}, page + D_BLOCKED);      // lock inc qword [rip+blocked]
    b.insert(b.end(), {0x31, 0xc0, 0xc3});                // xor eax, eax; ret
    const std::size_t pass = b.size();
    rip({0xf0, 0x48, 0xff, 0x05}, page + D_PASSED);       // lock inc qword [rip+passed]
    const std::size_t tramp = b.size();
    b.insert(b.end(), PRO_CREATE, PRO_CREATE + sizeof(PRO_CREATE));
    rip({0xff, 0x25}, page + D_CONT);                     // jmp [rip+cont]
    b[jneAt] = static_cast<u8>(tramp - (jneAt + 1));
    b[jeAt] = static_cast<u8>(pass - (jeAt + 1));
    return b;
}

// Our guard page if the site already jumps into one (left by an earlier load), else 0.
uptr ExistingGuard(uptr site) {
    u8 cur[6];
    if (!ReadMem(site, cur, 6) || cur[0] != 0xe9 || cur[5] != 0x90) return 0;
    int rel = 0;
    std::memcpy(&rel, cur + 1, 4);
    const uptr tgt = static_cast<uptr>(static_cast<long long>(site) + 5 + rel);
    const uptr page = tgt & ~static_cast<uptr>(0xfff);
    if (tgt != page + CODE) return 0;
    MEMORY_BASIC_INFORMATION m{};
    if (VirtualQuery(reinterpret_cast<const void*>(page), &m, sizeof(m)) == 0) return 0;
    if (m.State != MEM_COMMIT || m.Protect != PAGE_EXECUTE_READWRITE) return 0;
    if (Q(page + D_MAGIC) != MAGIC || Q(page + D_CONT) != site + sizeof(PRO_CREATE)) return 0;
    return page;
}

void W(uptr page, uptr off, u64 v) { *reinterpret_cast<volatile u64*>(page + off) = v; }

}  // namespace

bool SilenceInstall(uptr image, uptr clone, bool pass) {
    if (!clone) return false;
    g_pass.store(pass);
    g_guardClone.store(clone);
    const uptr site = image + FN_CREATE_STREAM;
    if (const uptr page = ExistingGuard(site)) {
        W(page, D_CLONE, pass ? 1 : clone);
        W(page, D_KEEP, 0);
        g_guard.store(page);
        Log("silence: guard already in place, adopted (blocked %llu, passed %llu); %s", Q(page + D_BLOCKED),
            Q(page + D_PASSED), pass ? "passes" : "blocks");
        return true;
    }
    const uptr page = NearPage(image);
    if (!page) {
        Log("silence: no free page near the image; guard NOT installed");
        return false;
    }
    W(page, D_MAGIC, MAGIC);
    W(page, D_CLONE, pass ? 1 : clone);
    W(page, D_KEEP, 0);
    W(page, D_CONT, site + sizeof(PRO_CREATE));
    W(page, D_BLOCKED, 0);
    W(page, D_PASSED, 0);
    W(page, D_LAST, 0);
    const std::vector<u8> code = BuildStub(page);
    std::memcpy(reinterpret_cast<void*>(page + CODE), code.data(), code.size());
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(page + CODE), code.size());
    u8 jmp[6] = {0xe9, 0, 0, 0, 0, 0x90};
    const int rel = static_cast<int>(static_cast<long long>(page + CODE) - static_cast<long long>(site + 5));
    std::memcpy(jmp + 1, &rel, 4);
    std::string why;
    if (!PatchCode(site, PRO_CREATE, jmp, sizeof(jmp), &why)) {
        Log("silence: create_stream entry: %s (another patch active?): guard NOT installed", why.c_str());
        return false;   // the page stays unused
    }
    g_guard.store(page);
    Log("silence: guard installed (%zu bytes of code); %s", code.size(), pass ? "passes" : "blocks");
    return true;
}

void SilenceSetPass(bool pass) {
    const bool was = g_pass.exchange(pass);
    const uptr page = g_guard.load();
    const uptr clone = g_guardClone.load();
    if (!page || !clone) return;
    W(page, D_CLONE, pass ? 1 : clone);
    if (was != pass) Log("silence: guard %s our station's streams", pass ? "passes" : "blocks");
}

void SilenceBlock() {
    const uptr page = g_guard.exchange(0);
    const uptr clone = g_guardClone.load();
    if (!page || !clone) return;
    W(page, D_CLONE, clone);
    Log("silence: guard stays in place, blocking (blocked %llu, passed %llu)", Q(page + D_BLOCKED), Q(page + D_PASSED));
}

std::string SilenceStatus() {
    const uptr page = g_guard.load();
    if (!page) return "guard off";
    char b[96];
    std::snprintf(b, sizeof(b), "guard %s (blocked %llu passed %llu)", g_pass.load() ? "pass" : "block",
                  Q(page + D_BLOCKED), Q(page + D_PASSED));
    return b;
}

}  // namespace sr::station::detail
