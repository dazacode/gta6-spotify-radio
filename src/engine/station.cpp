// The station engine (station.hpp): finds the game image by its code, waits (reading only) until the radio is up,
// then adds the station (setup.rs), its guard (st_silence.cpp), its text (st_text.cpp) and its icon (st_icon.cpp).
// Ported from c4k3ss/GTA-VI-Spotify-Radio v0.3.2-rc.3 (MIT, see THIRD_PARTY.md): lib.rs, game.rs, setup.rs.
#include "station.hpp"

#include <windows.h>
#include <objbase.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "../hud.hpp"
#include "st_core.hpp"

namespace sr::station {

namespace detail {

std::atomic<uptr> g_image{0};
std::atomic<std::size_t> g_imageSize{0};
std::atomic<uptr> g_clone{0};

namespace {
std::atomic<void (*)(const std::string&)> g_logFn{nullptr};
}

void Log(const char* fmt, ...) {
    auto fn = g_logFn.load();
    if (!fn) return;
    char b[768];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    fn(std::string("station: ") + b);
}

}  // namespace detail

namespace {

using namespace detail;

// How the station gets its name on the wheel:
//  0 own key: our row gets joaat("vi_spotify_station"), answered by the text lookup hook (st_text.cpp);
//  1 The Vault: the reference's method, The Vault's text object points at our label (restored on Stop);
//  2 auto: own key, and The Vault method if the wheel shows our station but never asks the lookup for our key
//    (or the text object vtable cannot be learned). The outcome is kept in the clone page for the next load.
constexpr int kNameOwn = 0, kNameVault = 1, kNameAuto = 2;
int nameMode = kNameAuto;

constexpr u32 GAME_TIMESTAMP = 0x6af783d4;

Options g_opts;
HANDLE g_thread = nullptr;
HANDLE g_quit = nullptr;
std::atomic<int> g_found{0};          // 0 looking, 1 the game, 2 another build
std::atomic<bool> g_ready{false}, g_installed{false}, g_carrier{false};
// the name (engine thread writes, Stop reads after it is gone; atomics for Status)
std::atomic<int> g_nameMethod{-1};    // -1 not yet, kNameOwn, kNameVault
std::atomic<bool> g_ownActive{false}; // our key is on the row and answered
std::atomic<bool> g_ownConfirmed{false};
std::atomic<uptr> g_vaultObj{0}, g_vaultOld{0};

bool Quit() { return WaitForSingleObject(g_quit, 0) == WAIT_OBJECT_0; }
bool Nap(DWORD ms) { return WaitForSingleObject(g_quit, ms) == WAIT_TIMEOUT; }

unsigned long long X(uptr v) { return static_cast<unsigned long long>(v); }

template <class F>
bool Retry(const char* what, int tries, DWORD ms, F f) {
    std::string last;
    for (int i = 0; i < tries; ++i) {
        std::string err;
        if (f(&err)) {
            if (i > 0) Log("%s: ok on try %d", what, i + 1);
            return true;
        }
        if (err != last) {
            Log("%s: %s (try %d/%d)", what, err.c_str(), i + 1, tries);
            last = err;
        }
        if (i + 1 < tries && !Nap(ms)) {
            Log("%s: stop requested", what);
            return false;
        }
    }
    Log("%s: gave up after %d tries", what, tries);
    return false;
}

// ---- readiness (setup.rs template_ready / ui_ready) ----

bool TemplateLayout(uptr tpl) {
    return Q(tpl) == tpl && Q(tpl + 0x18) == tpl + 0x20 && Q(tpl + 0x190) == tpl + 0x198 && Q(tpl + 0x268) == tpl + 0x270;
}

bool TemplateReady(uptr r) {
    const u32 count = StationCount(r), wheel = WheelCount(r);
    std::size_t i = 0;
    uptr st = 0;
    // our clone already in (a reload): it took one wheel place
    if (count >= 100 && count < 255 && wheel >= 20 && wheel <= 25 && FindInList(r, RC_HASH, &i, &st)) return true;
    if (count < 100 || count >= 255 || wheel < 20 || wheel > 24) return false;
    return FindInList(r, TEMPLATE, &i, &st) && TemplateLayout(st) && Q(st + ST_ASSET) != 0;
}

bool UiReady(uptr r) { return FindRow(r, RC_HASH) || FindRow(r, NAME_DONOR); }

// lib.rs wait_ready (without The Vault's text: that is the name step's business). Returns R, or 0 on Stop.
uptr WaitReady(uptr image) {
    const ULONGLONG t0 = GetTickCount64();
    std::string last;
    for (;;) {
        const uptr r = RadioObject(image);
        std::string missing;
        if (!r) {
            missing = "radio object";
        } else {
            if (!TemplateReady(r)) missing += "stations, ";
            if (!UiReady(r)) missing += "wheel UI table, ";
            if (!IconReady(image)) missing += "icon slots, ";
            if (!missing.empty()) missing.resize(missing.size() - 2);
        }
        const unsigned waited = static_cast<unsigned>((GetTickCount64() - t0) / 1000);
        if (missing.empty()) {
            if (waited >= 2) {
                Log("ready after %u s; settling 5 s", waited);
                if (!Nap(5000)) return 0;
            }
            return RadioObject(image);
        }
        if (missing != last) {
            Log("waiting for %s (%u s)", missing.c_str(), waited);
            last = missing;
        }
        if (!Nap(2000)) return 0;
    }
}

// ---- the station (setup.rs add_station / patch_ui) ----

uptr AddStation(uptr r, std::string* err) {
    std::size_t i = 0;
    uptr s = 0;
    if (FindInList(r, RC_HASH, &i, &s)) {
        Log("our station is already in the list at %zu: adopted", i);
        return s;
    }
    uptr tpl = 0;
    std::size_t ti = 0;
    if (!FindInList(r, TEMPLATE, &ti, &tpl)) { *err = "template station (VCRR) not in the list"; return 0; }
    if (!TemplateLayout(tpl)) { *err = "template self pointers do not match the known layout"; return 0; }
    const u32 count = StationCount(r), wheel = WheelCount(r);
    if (count < 100 || count >= 255 || wheel < 20 || wheel > 24 || wheel >= count) {
        char b[64];
        std::snprintf(b, sizeof(b), "unexpected count %u / wheel %u", count, wheel);
        *err = b;
        return 0;
    }
    const uptr asset = Q(tpl + ST_ASSET);
    if (!PtrOk(asset)) { *err = "template has no asset record"; return 0; }
    std::vector<u8> st(ST_SIZE), a(AS_MAX);
    if (!ReadMem(tpl, st.data(), ST_SIZE) || !ReadMem(asset, a.data(), AS_MAX)) {
        *err = "template not readable";
        return 0;
    }
    const uptr page = reinterpret_cast<uptr>(VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!page) { *err = "VirtualAlloc failed"; return 0; }
    std::size_t alen = AS_MAX;
    for (std::size_t k = 12; k < AS_MAX - 5; ++k)
        if (a[k] == 0x10 && a[k + 2] == 0xa0 && a[k + 3] == 0xaa && a[k + 4] == 0xaa) { alen = k; break; }
    std::memset(a.data() + alen, 0, AS_MAX - alen);
    u8* p = reinterpret_cast<u8*>(page);
    std::memcpy(p, st.data(), ST_SIZE);
    std::memcpy(p + AS_OFF, a.data(), AS_MAX);
    auto wq = [&](uptr off, u64 v) { std::memcpy(p + off, &v, 8); };
    auto wd = [&](uptr off, u32 v) { std::memcpy(p + off, &v, 4); };
    auto fill0 = [&](uptr from, uptr to) { std::memset(p + from, 0, to - from); };
    // self pointers, asset pointer
    wq(0, page);
    wq(0x18, page + 0x20);
    wq(0x190, page + 0x198);
    wq(0x268, page + 0x270);
    wq(ST_ASSET, page + AS_OFF);
    // add3 resets: empty stream list, PS5 T3 resets shifted -8 from +0x330, no physical slot
    wd(0x14, 0);
    fill0(0x20, 0x120);
    wq(0x330, 0xffffffff);
    wd(0x338, 0);
    wq(0x340, 0x7f);
    wq(0x348, 0x7f);
    fill0(0x350, 0x360);
    fill0(0x368, 0x3a0);
    wq(0x3a0, 0xbff0000000000000ull);
    fill0(0x3e7, 0x60a);
    wd(ST_SLOT, 0xffffffff);
    // asset: our hash, no tracks, no refs, no stereo submix effect
    wd(AS_OFF + 8, RC_HASH);
    if (alen > 0x48) {
        wd(AS_OFF + 0x3c, 0);
        fill0(AS_OFF + 0x40, AS_OFF + alen);
    }
    wd(AS_OFF + 0x38, 0);
    wd(AS_OFF + 0x14, 0xffffffff);
    fill0(AS_OFF + 0x18, AS_OFF + 0x40);
    wd(AS_OFF + 0x2c, 0xffffffff);
    Log("clone page %llx from template list[%zu] (asset %zx bytes)", X(page), ti, alen);
    g_clone.store(page);   // before the insert: the guard and hooks must already know it
    // list insert: list[count] = list[wheel]; count+1; list[wheel] = clone; wheel+1; changed
    const uptr l = r + O_LIST;
    WQ(l + 8 * count, Q(l + 8 * wheel));
    WD(r + O_COUNT, count + 1);
    WQ(l + 8 * wheel, page);
    WD(r + O_WHEEL, wheel + 1);
    WD(r + O_CHANGE, 1);
    Log("station inserted at wheel slot %u; count %u -> %u", wheel, count, count + 1);
    return page;
}

// Our state in the clone page (st_core.hpp CS_*), if the clone is a page of the kind we make.
bool CloneStateOk(uptr clone) { return clone && (clone & 0xfff) == 0 && Readable(clone, 0x1000); }

void EnsureCloneState(uptr clone) {
    if (!CloneStateOk(clone) || Q(clone + CS_MAGIC) == CS_MAGIC_V) return;
    for (uptr o = CS_TEXT; o < 0xF40; o += 8) WQ(clone + o, 0);
    WQ(clone + CS_MAGIC, CS_MAGIC_V);
}

// The UI row: the donor row becomes ours (hash, text key, the template's icon). Idempotent.
bool PatchUi(uptr r, u32 key, std::string* err) {
    uptr tab = 0;
    std::size_t n = 0;
    if (!UiTable(r, &tab, &n)) { *err = "wheel UI table not there"; return false; }
    uptr ours = 0;
    u64 icon = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const uptr e = tab + i * ROW_SIZE;
        const u32 h = D(e);
        if (h == TEMPLATE) icon = Q(e + 8);
        if (h == RC_HASH || h == NAME_DONOR) ours = e;
    }
    if (!ours) { *err = "neither our row nor the donor row in the UI table"; return false; }
    WD(ours, RC_HASH);
    WD(ours + 4, key);
    if (icon) WQ(ours + 8, icon);
    SetChanged(r);
    Log("UI row: hash %08x, text key %08x%s, icon %s", RC_HASH, key, key == VAULT_KEY ? " (The Vault's)" : " (ours)",
        icon ? "VCRR's" : "unchanged");
    return true;
}

bool SetRowKey(uptr r, u32 key) {
    const uptr row = FindRow(r, RC_HASH);
    if (!row) return false;
    WD(row + 4, key);
    SetChanged(r);
    return true;
}

// ---- The Vault method (setup.rs set_name) ----

// obj if it is a text object {vtable, char*} holding The Vault's text, or our label.
uptr VaultTextObj(uptr obj, uptr clone) {
    if (!PtrOk(obj)) return 0;
    u64 sp = 0;
    if (!CopyRpm(obj + 8, &sp, 8) || !PtrOk(sp)) return 0;
    if (clone && sp == clone + NAME_OFF) return obj;
    char s[10];
    if (!CopyRpm(sp, s, sizeof(s))) return 0;
    return std::memcmp(s, "The Vault\0", 10) == 0 ? obj : 0;
}

uptr TextAtKnown(uptr clone) {
    u8 e[16];
    if (!CopyRpm(KNOWN_ENTRY, e, 16)) return 0;
    u32 key = 0, zero = 1;
    u64 obj = 0;
    std::memcpy(&key, e, 4);
    std::memcpy(&zero, e + 4, 4);
    std::memcpy(&obj, e + 8, 8);
    return key == VAULT_KEY && zero == 0 ? VaultTextObj(obj, clone) : 0;
}

// Every private region, for the key table entry {key, 0, obj} whose obj holds The Vault's text (copied out in chunks
// with ReadProcessMemory: memory the game frees meanwhile fails the copy instead of faulting). Stops on Stop.
uptr FindTextScan(uptr clone) {
    constexpr std::size_t CHUNK = 1 << 20;
    std::vector<u8> buf(CHUNK + 16);
    uptr a = 0;
    MEMORY_BASIC_INFORMATION m{};
    const ULONGLONG t0 = GetTickCount64();
    while (a < 0x7fffffff0000ull) {
        if (VirtualQuery(reinterpret_cast<const void*>(a), &m, sizeof(m)) == 0) break;
        const uptr base = reinterpret_cast<uptr>(m.BaseAddress);
        const std::size_t size = m.RegionSize;
        if (m.State == MEM_COMMIT && m.Type == MEM_PRIVATE && (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0 &&
            size <= (512u << 20)) {
            for (std::size_t off = 0; off < size; off += CHUNK) {
                if (Quit()) return 0;
                const std::size_t want = size - off < CHUNK + 16 ? size - off : CHUNK + 16;
                SIZE_T got = 0;
                ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(base + off), buf.data(), want, &got);
                for (std::size_t i = 0; i + 16 <= got; i += 8) {
                    u32 key = 0, zero = 1;
                    std::memcpy(&key, buf.data() + i, 4);
                    if (key != VAULT_KEY) continue;
                    std::memcpy(&zero, buf.data() + i + 4, 4);
                    if (zero != 0) continue;
                    u64 obj = 0;
                    std::memcpy(&obj, buf.data() + i + 8, 8);
                    if (const uptr o = VaultTextObj(obj, clone)) {
                        Log("The Vault's text found by a scan in %llu ms", GetTickCount64() - t0);
                        return o;
                    }
                }
            }
        }
        a = base + size;
    }
    return 0;
}

bool SetVaultName(uptr clone, std::string* err) {
    uptr obj = 0;
    if (CloneStateOk(clone)) obj = VaultTextObj(Q(clone + CS_VAULT_OBJ), clone);
    if (!obj) obj = TextAtKnown(clone);
    if (!obj) obj = FindTextScan(clone);
    if (!obj) { *err = Quit() ? "stopped" : "The Vault's text object not found"; return false; }
    const uptr buf = clone + NAME_OFF;
    std::string name = g_opts.name;
    std::size_t n = name.size() < NAME_MAX - 1 ? name.size() : NAME_MAX - 1;
    while (n > 0 && n < name.size() && (static_cast<unsigned char>(name[n]) & 0xC0) == 0x80) --n;
    char label[NAME_MAX] = {};
    std::memcpy(label, name.data(), n);
    WriteMem(buf, label, NAME_MAX);
    const uptr old = Q(obj + 8);
    uptr keep = old;
    if (old == buf) keep = CloneStateOk(clone) ? Q(clone + CS_VAULT_OLD) : 0;   // left pointing at us by a crash
    g_vaultOld.store(keep);
    g_vaultObj.store(obj);
    if (CloneStateOk(clone)) {
        WQ(clone + CS_VAULT_OBJ, obj);
        if (keep) WQ(clone + CS_VAULT_OLD, keep);
    }
    TextSetModel(Q(obj));
    WQ(obj + 8, buf);
    Log("station name: The Vault's text now points at our label (\"%s\")", label);
    return true;
}

void RestoreVaultName(uptr clone) {
    const uptr obj = g_vaultObj.exchange(0);
    const uptr old = g_vaultOld.exchange(0);
    if (!obj || !old || !clone) return;
    if (Q(obj + 8) == clone + NAME_OFF && PtrOk(old)) {
        WQ(obj + 8, old);
        Log("station name: The Vault's text pointer restored");
    }
}

// ---- the engine thread ----

struct NameState {
    ULONGLONG since = 0;           // own method chosen (waiting for the vtable)
    u64 nameBase = 0, songBase = 0;
    int wheelTicks = 0;
    int vaultTries = 0;
    ULONGLONG vaultNext = 0;
    bool waitLogged = false;
};

void SwitchToVault(uptr r, uptr clone, NameState* ns, const char* why) {
    Log("station name: %s; switching to The Vault method", why);
    g_nameMethod.store(kNameVault);
    if (g_ownActive.exchange(false)) SetRowKey(r, VAULT_KEY);
    TextAnswerName(false);
    if (CloneStateOk(clone)) WD(clone + CS_NAMEMODE, 2);
    ns->vaultTries = 0;
    ns->vaultNext = GetTickCount64();
}

void NameTick(uptr image, uptr clone, NameState* ns) {
    const uptr r = RadioObject(image);
    if (!r) return;
    const ULONGLONG now = GetTickCount64();
    const int method = g_nameMethod.load();
    if (method == kNameVault) {
        if (g_vaultObj.load() || ns->vaultTries >= 6 || now < ns->vaultNext) return;
        std::string err;
        if (SetRowKey(r, VAULT_KEY) && SetVaultName(clone, &err)) {
            SetChanged(r);
            return;
        }
        if (++ns->vaultTries >= 6) Log("station name: The Vault method gave up (%s)", err.c_str());
        ns->vaultNext = now + 10000;
        return;
    }
    if (method != kNameOwn) return;
    if (!g_ownActive.load()) {
        if (TextModelKnown()) {
            ns->nameBase = TextNameRequests();
            ns->songBase = TextSongRequestsTuned();
            ns->wheelTicks = 0;
            TextAnswerName(true);
            if (SetRowKey(r, TextNameKey())) {
                g_ownActive.store(true);
                Log("station name: our own text key %08x on the row (\"%s\")", TextNameKey(), g_opts.name.c_str());
            }
        } else if (now - ns->since > 60000) {
            if (nameMode == kNameAuto) SwitchToVault(r, clone, ns, "the text object vtable was not learned in 60 s");
            else if (!ns->waitLogged) {
                Log("station name: still waiting to learn the text object vtable");
                ns->waitLogged = true;
            }
        }
        return;
    }
    if (g_ownConfirmed.load()) return;
    if (TextNameRequests() > ns->nameBase) {
        g_ownConfirmed.store(true);
        if (CloneStateOk(clone)) WD(clone + CS_NAMEMODE, 1);
        Log("station name: the wheel asked the text lookup for our name key: own-key method works");
        return;
    }
    // the radio wheel open on our station (quick select shown, our station tuned, the song keys being asked) and
    // still no request for our name key: the wheel does not take station names from the lookup
    const u64 songs = TextSongRequestsTuned();
    if (sr::hud::Visible(sr::hud::kQuickSelect) == 1 && OursTuned(nullptr) && songs > ns->songBase) {
        ++ns->wheelTicks;
        if (ns->wheelTicks == 1) Log("station name: wheel open on our station; watching for our name key");
    }
    ns->songBase = songs;
    if (nameMode == kNameAuto && ns->wheelTicks >= 15)
        SwitchToVault(r, clone, ns, "the wheel showed our station for 1.5 s without asking for our name key");
}

void Run() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    uptr image = 0;
    // 1. the game image, by its code
    {
        const ULONGLONG t0 = GetTickCount64();
        ULONGLONG otherSince = 0;
        bool waitLogged = false;
        for (;;) {
            const ImageScan s = ScanModules();
            const ULONGLONG now = GetTickCount64();
            if (s.kind == ImageScan::Game) {
                image = s.base;
                g_imageSize.store(s.size);
                g_image.store(image);
                g_found.store(1);
                Log("game image %s at %llx size %zx: code of build 1.0.2.1 (%d/%d sites)", s.name.c_str(), X(s.base),
                    s.size, s.hits, s.sites);
                break;
            }
            if (s.kind == ImageScan::Other) {
                if (!otherSince) otherSince = now;
                if (now - otherSince >= 60000) {
                    g_found.store(2);
                    Log("unsupported game build: %s has other code (%d/%d sites of 1.0.2.1); nothing patched",
                        s.name.c_str(), s.hits, s.sites);
                    CoUninitialize();
                    return;
                }
            } else {
                otherSince = 0;
            }
            if (!waitLogged && now - t0 >= 60000) {
                Log("waiting for the game image (none loaded yet)");
                waitLogged = true;
            }
            if (!Nap(1000)) { CoUninitialize(); return; }
        }
    }
    const u32 ts = PeTimestamp(image);
    Log("image header timestamp %08x%s", ts, ts == GAME_TIMESTAMP ? "" : " (not 1.0.2.1's; edited by the runtime?)");
    // 2. the radio
    uptr r = WaitReady(image);
    if (!r) {
        Log("start-up stopped (stop requested or radio object gone)");
        CoUninitialize();
        return;
    }
    g_ready.store(true);
    {
        std::string wheel;
        char t[16];
        const u32 n = WheelCount(r);
        for (u32 i = 0; i < n && i < 32; ++i) {
            std::snprintf(t, sizeof(t), "%s%08x", i ? " " : "", StationHash(StationAt(r, i)));
            wheel += t;
        }
        Log("radio object: stations %u, wheel %u [%s], radio on %d", StationCount(r), n, wheel.c_str(), RadioOn(r) ? 1 : 0);
    }
    // 3. the station
    uptr clone = 0;
    if (!Retry("add station", 30, 2000, [&](std::string* err) {
            r = RadioObject(image);
            clone = r ? AddStation(r, err) : 0;
            if (!r) *err = "radio object gone";
            return clone != 0;
        })) {
        CoUninitialize();
        return;
    }
    g_clone.store(clone);
    EnsureCloneState(clone);
    // 4. the guard first: self-contained, survives unloads
    SilenceInstall(image, clone, g_carrier.load());
    // 5. the text hooks (before the row gets our key: it must resolve the moment the wheel asks)
    const bool textOk = TextInstall(image, clone);
    TextSetName(g_opts.name);
    // 6. the row and the name
    const u32 prev = CloneStateOk(clone) ? D(clone + CS_NAMEMODE) : 0;
    int method = kNameOwn;
    if (!textOk || nameMode == kNameVault || (nameMode == kNameAuto && prev == 2)) method = kNameVault;
    if (method == kNameOwn && prev == 1) g_ownConfirmed.store(true);
    g_nameMethod.store(method);
    NameState ns;
    ns.since = GetTickCount64();
    const bool ownNow = method == kNameOwn && TextModelKnown();
    if (ownNow) TextAnswerName(true);
    const bool rowOk = Retry("UI row", 30, 2000, [&](std::string* err) {
        r = RadioObject(image);
        if (!r) { *err = "radio object gone"; return false; }
        return PatchUi(r, ownNow ? TextNameKey() : VAULT_KEY, err);
    });
    if (ownNow && rowOk) {
        g_ownActive.store(true);
        Log("station name: our own text key %08x on the row (\"%s\")", TextNameKey(), g_opts.name.c_str());
    }
    if (method == kNameVault) {
        Log("station name: The Vault method (%s)", !textOk ? "no text lookup hook" : nameMode == kNameVault ? "chosen" : "an earlier load found the own key unused");
        ns.vaultNext = GetTickCount64();
    } else if (!ownNow) {
        Log("station name: waiting to learn the text object vtable from the game's lookups (The Vault's name until then)");
    }
    if (rowOk) NameTick(image, clone, &ns);   // The Vault method's first try now
    // 7. the wheel icon (1/2/8 = not there yet)
    if (rowOk) {
        Retry("icon", 24, 5000, [&](std::string* err) {
            const int rc = IconInstall(image, RadioObject(image));
            if (rc == 0) return true;
            if (rc == 1 || rc == 2 || rc == 8) {
                *err = "not ready (" + std::to_string(rc) + ")";
                return false;
            }
            Log("icon install failed: %d (not retried)", rc);
            return true;
        });
    }
    g_installed.store(rowOk);
    Log("installed: clone %llx, %s, %s", X(clone), TextStatus().c_str(), SilenceStatus().c_str());
    // 8. keep the icon in its slot, the cover current, the name method settled
    bool modelLogged = TextModelKnown();
    while (Nap(100)) {
        IconCoverTick();
        IconKeep(image);
        if (rowOk) NameTick(image, clone, &ns);
        if (!modelLogged && TextModelKnown()) {
            modelLogged = true;
            Log("text: text object vtable learned from the game's lookups; song text and own-key name on");
        }
    }
    // on this thread: the title's TLS is set up here for the game calls the icon check makes
    IconRemove(image);
    CoUninitialize();
}

DWORD WINAPI ThreadMain(void*) {
    Run();
    return 0;
}

}  // namespace

void Start(const Options& o) {
    if (g_thread) {
        Log("already running");
        return;
    }
    g_opts = o;
    g_logFn.store(o.log);
    g_found.store(0);
    g_ready.store(false);
    g_installed.store(false);
    g_nameMethod.store(-1);
    g_ownActive.store(false);
    g_ownConfirmed.store(false);
    g_vaultObj.store(0);
    g_vaultOld.store(0);
    g_clone.store(0);
    IconReset(o.albumArt, o.dataDir);
    if (!g_quit) g_quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ResetEvent(g_quit);
    g_thread = CreateThread(nullptr, 0, &ThreadMain, nullptr, 0, nullptr);
    if (!g_thread) Log("could not start its thread");
}

void Stop() {
    if (!g_thread) return;
    SetEvent(g_quit);
    if (WaitForSingleObject(g_thread, 15000) == WAIT_TIMEOUT) {
        Log("engine thread still busy after 15 s; waiting for it");
        WaitForSingleObject(g_thread, INFINITE);
    }
    CloseHandle(g_thread);
    g_thread = nullptr;
    const uptr image = g_image.load();
    const uptr clone = g_clone.load();
    const uptr r = RadioObject(image);
    // the row goes back to The Vault's key before the lookup hook goes: a key of ours nobody answers must never be
    // on the wheel
    if (g_ownActive.exchange(false) && r) SetRowKey(r, VAULT_KEY);
    TextAnswerName(false);
    RestoreVaultName(clone);
    TextRemove();
    SilenceBlock();
    g_installed.store(false);
    g_clone.store(0);
    if (image) Log("stopped (patches undone; the station and its guard stay for the next load)");
}

bool Installed() { return g_installed.load(); }
std::uintptr_t Image() { return g_image.load(); }
std::uintptr_t Clone() { return g_clone.load(); }

bool PlayerTuned() {
    const uptr image = g_image.load(), clone = g_clone.load();
    if (!image || !clone) return false;
    const uptr r = RadioObject(image);
    return r && PlayerStation(image, r) == clone && RadioOn(r);
}

int WheelSelected() {
    if (!g_installed.load()) return -1;
    if (!RadioObject(g_image.load())) return -1;
    return OursTuned(nullptr) ? 1 : 0;
}

void SetSong(const std::string& title, const std::string& artist) { TextSetSong(title, artist); }
void SetCover(const std::wstring& imagePath) { IconSetCover(imagePath); }

void SetCarrier(bool pass) {
    g_carrier.store(pass);
    SilenceSetPass(pass);
}

std::string Status() {
    const int found = g_found.load();
    std::string s = "station: ";
    if (found == 0) return s + "looking for the game image";
    if (found == 2) return s + "other game build, nothing patched";
    if (!g_ready.load()) return s + "game found, waiting for the radio";
    s += g_installed.load() ? "installed" : (g_thread ? "installing" : "stopped");
    const int m = g_nameMethod.load();
    char b[96];
    std::snprintf(b, sizeof(b), ", name %s%s (own key asked %llu)",
                  m == kNameVault ? (g_vaultObj.load() ? "vault" : "vault-pending") :
                  m == kNameOwn ? (g_ownActive.load() ? "own" : "own-pending") : "-",
                  g_ownConfirmed.load() ? "+confirmed" : "", static_cast<unsigned long long>(TextNameRequests()));
    s += b;
    s += ", " + TextStatus() + ", " + SilenceStatus() + ", " + IconStatus();
    s += PlayerTuned() ? ", tuned" : "";
    return s;
}

}  // namespace sr::station
