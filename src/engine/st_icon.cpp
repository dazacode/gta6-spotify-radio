// The wheel tile (icon.rs + art.rs). The wheel resolves a row's 64-bit icon key through the asset registry to a texture
// slot (`g_tex_mip_slots`, 16-byte entries {texture, refs, flags}) and draws that texture's view (+0x28). We make our
// own texture with the title's creation thunk, over a buffer of ours holding 256x256 RGBA8 rows (bind bit 5 -> linear
// layout, uploaded without detiling), put it in The Vault's icon slot (an off-wheel station) and give our row The
// Vault's icon key. Covers: a texture per cover (bounded cache); the stable texture's view gets the cover's
// descriptor record (+0x18), so a draw already submitted keeps its old record. If the game lets go of the slot (a save
// loads), every texture of ours is forgotten and a new one made once the icon is loaded again.
//
// Runs on the engine thread only (IconKeep / IconCoverTick / IconInstall), and IconRemove after that thread is gone;
// SetCover only queues a path.
#include <windows.h>
#include <intrin.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>

#include "st_core.hpp"

namespace sr::station::detail {
namespace {

// rage_tex_desc: The Vault icon's class description, format R8G8B8A8_UNORM (0x1c), swizzle byte (+8) zero: the
// D3D description then has layout word 0x100 (linear rows).
constexpr u8 DESC[16] = {0x00, 0x01, 0x00, 0x01, 0x01, 0x00, 0x01, 0x1c, 0x00, 0x00, 0x01, 0x00, 0x40, 0x00, 0x00, 0x00};
constexpr u64 BIND = 8;            // shader resource
constexpr std::size_t SPARE = 256; // every buffer handed to title code is this big and zeroed (see icon.rs SPARE)
constexpr std::size_t MAX_COVERS = 32;
constexpr ULONGLONG ART_EVERY_MS = 250;
constexpr std::size_t BUF_BYTES = 0x40000;   // == PIXELS

std::atomic<uptr> g_tex{0};          // content wanted on the wheel: the base texture or a cover's
std::atomic<uptr> g_iconTex{0};      // the stable texture in the slot
std::atomic<uptr> g_iconRecord{0};   // its own descriptor record (the Spotify icon)
std::atomic<uptr> g_viewRecord{0};   // what Keep last left in the stable view (0: not written again)
std::atomic<uptr> g_iconBuf{0};      // base pixels
std::atomic<uptr> g_slotEntry{0};
std::atomic<uptr> g_oldTex{0};
std::atomic<uptr> g_oldRowIcon{0};
std::atomic<int> g_coverCount{0};
std::atomic<bool> g_coverShown{false};
std::vector<uptr> g_ours;            // textures we made since the game last let go of the slot

struct Cover {
    u64 hash;
    uptr buf;
    uptr tex;
    u64 used;
};
struct Want {
    bool cover;
    u64 hash;
    std::vector<u8> px;
};
std::optional<Want> g_want;
std::optional<u64> g_shown;
std::vector<Cover> g_covers;
u64 g_uses = 0;
ULONGLONG g_artAt = 0;
bool g_spareChecked = false;

bool g_albumArt = true;
std::wstring g_dataDir;

// SetCover's queue (any thread)
std::mutex g_coverMu;
std::wstring g_coverPath;
u64 g_coverSeq = 0;
// CoverTick (engine thread)
u64 g_seenSeq = 0;
std::wstring g_curPath;
int g_tries = -1;   // -1: nothing to read
ULONGLONG g_nextTry = 0, g_emptySince = 0;
std::string g_lastErr;

thread_local bool t_tlsDone = false;

u64 PixelHash(const std::vector<u8>& px) {
    u64 h = 0xcbf29ce484222325ull;
    for (std::size_t i = 0; i + 16 <= px.size(); i += 16)
        for (std::size_t k = 0; k < 3; ++k) h = (h ^ px[i + k]) * 0x100000001b3ull;
    return h;
}

// larp's tls_ready: the title's TLS block for this thread, made if its byte +8 is still 0 (once per thread).
void TlsReady(uptr image) {
    if (t_tlsDone) return;
    t_tlsDone = true;
    const uptr array = static_cast<uptr>(__readgsqword(0x58));
    const u32 idx = D(image + G_TLS_INDEX);
    const uptr block = PtrOk(array) ? Q(array + 8ull * idx) : 0;
    if (block == 0 || B(block + 8) == 0) {
        u64 b = 0;
        const bool ok = SafeCall(image + FN_TLS_INIT, nullptr, 0, &b);
        Log("icon: title TLS init %s (block was %s)", ok ? "done" : "FAULTED", block ? "not ready" : "missing");
    }
}

bool SlotIndex(uptr image, u64 key, std::size_t* idx) {
    const u64 a[1] = {key};
    u64 slot = 0;
    if (!SafeCall(image + FN_LOOKUP, a, 1, &slot) || !PtrOk(slot)) return false;
    *idx = static_cast<std::size_t>(Q(slot) >> 48);
    return true;
}

// The Vault icon's slot entry, once the game has given that icon a slot holding a texture.
uptr VaultEntry(uptr image) {
    std::size_t idx = 0;
    if (!SlotIndex(image, VAULT_ICON_KEY, &idx)) return 0;
    const uptr slots = Q(image + G_SLOTS);
    if (idx == 0 || !PtrOk(slots)) return 0;
    const uptr e = slots + 16 * idx;
    return Q(e) ? e : 0;
}

void SpareUsed(const char* what, const u8* buf, std::size_t used) {
    for (std::size_t i = used; i < SPARE; ++i)
        if (buf[i]) {
            Log("icon: %s has bytes written past its first %zu (at +%zx); kept inside the spare room", what, used, i);
            return;
        }
}

// A texture of ours over buf (PIXELS bytes, filled before). 0 = failed.
uptr CreateOver(uptr image, uptr buf) {
    alignas(16) u8 desc[SPARE] = {};
    alignas(16) u8 placement[SPARE] = {};
    alignas(16) u8 clear[SPARE] = {};
    std::memcpy(desc, DESC, sizeof(DESC));
    const u64 b = buf, n = PIXELS;
    std::memcpy(placement + 0x10, &b, 8);
    std::memcpy(placement + 0x18, &n, 8);
    const u64 a[10] = {VAULT_ICON_KEY, reinterpret_cast<u64>(desc), 1, 2, reinterpret_cast<u64>(placement), BIND, 0,
                       reinterpret_cast<u64>(clear), 0, 0};
    u64 t = 0;
    if (!SafeCall(image + FN_CREATE, a, 10, &t)) {
        Log("icon: texture creation FAULTED");
        return 0;
    }
    if (!g_spareChecked) {
        g_spareChecked = true;
        SpareUsed("desc", desc, sizeof(DESC));
        SpareUsed("placement", placement, 48);
        SpareUsed("clear", clear, 16);
    }
    if (!PtrOk(t)) return 0;
    g_ours.push_back(static_cast<uptr>(t));
    return static_cast<uptr>(t);
}

bool Ours(uptr t) {
    for (uptr o : g_ours)
        if (o == t) return true;
    return false;
}

// The draw path reads texture+0x28 -> view+0x18 -> descriptor record.
uptr ViewRecord(uptr tex) {
    if (!PtrOk(tex)) return 0;
    const uptr view = Q(tex + 0x28);
    return PtrOk(view) ? Q(view + 0x18) : 0;
}

bool RetargetView(uptr view, uptr record) {
    if (!PtrOk(view) || !record || Q(view + 0x18) == record) return false;
    return WQ(view + 0x18, record);
}

// RetargetView only while the view still holds what Keep left there (left; 0 = stopped). Returns what is left now.
uptr SteerView(uptr view, uptr left, uptr record) {
    if (!left || !PtrOk(view) || Q(view + 0x18) != left) return 0;
    return RetargetView(view, record) ? record : left;
}

void ShowArt(std::optional<std::pair<u64, std::vector<u8>>> cover) {
    if (cover && cover->second.size() != PIXELS) return;
    Want w;
    w.cover = cover.has_value();
    if (cover) {
        w.hash = cover->first;
        w.px = std::move(cover->second);
    } else {
        w.hash = 0;
    }
    g_want = std::move(w);
}

// What the wheel shows or is about to: a cover's hash, or nothing for the Spotify icon.
std::optional<u64> ArtTarget() {
    if (g_want) return g_want->cover ? std::optional<u64>(g_want->hash) : std::nullopt;
    return g_shown;
}

void Art(uptr image) {
    const uptr icon = g_iconTex.load();
    if (!icon) return;
    const ULONGLONG now = GetTickCount64();
    if (g_artAt && now - g_artAt < ART_EVERY_MS) return;
    if (!g_want) return;
    Want want = std::move(*g_want);
    g_want.reset();
    g_artAt = now;
    if (!want.cover) {
        g_shown.reset();
        g_coverShown.store(false);
        if (g_tex.exchange(icon) != icon) Log("icon: no cover: the Spotify icon again");
        return;
    }
    const u64 use = ++g_uses;
    for (Cover& c : g_covers)
        if (c.tex && c.hash == want.hash) {
            c.used = use;
            g_shown = want.hash;
            g_tex.store(c.tex);
            g_coverShown.store(true);
            Log("icon: cover -> kept texture");
            return;
        }
    const uptr shown = g_tex.load();
    std::size_t slot = g_covers.size();
    for (std::size_t i = 0; i < g_covers.size(); ++i)
        if (!g_covers[i].tex) { slot = i; break; }
    if (slot == g_covers.size()) {
        if (g_covers.size() < MAX_COVERS) {
            const uptr buf = reinterpret_cast<uptr>(VirtualAlloc(nullptr, BUF_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!buf) { Log("icon: no memory for a cover"); return; }
            g_covers.push_back(Cover{0, buf, 0, 0});
            g_coverCount.store(static_cast<int>(g_covers.size()));
        } else {
            // the one shown longest ago, never the one on the wheel
            u64 best = ~0ull;
            for (std::size_t i = 0; i < g_covers.size(); ++i)
                if (g_covers[i].tex != shown && g_covers[i].used < best) { best = g_covers[i].used; slot = i; }
            if (slot == g_covers.size()) return;
        }
    }
    Cover& c = g_covers[slot];
    // the old cover goes first: a failed creation leaves the entry empty, never with pixels it does not show
    c.hash = 0;
    c.tex = 0;
    std::memcpy(reinterpret_cast<void*>(c.buf), want.px.data(), PIXELS);
    const uptr t = CreateOver(image, c.buf);
    if (!t || !ViewRecord(t)) {
        Log("icon: cover texture/view not ready; not cached, the wheel keeps what it shows");
        return;
    }
    c.hash = want.hash;
    c.tex = t;
    c.used = use;
    g_shown = want.hash;
    g_tex.store(t);
    g_coverShown.store(true);
    Log("icon: cover -> new texture (buffer %zu)", slot);
}

// The game let go of the texture in The Vault's slot: nothing made before is used again (see icon.rs).
void ForgetTextures() {
    g_slotEntry.store(0);
    g_iconTex.store(0);
    g_tex.store(0);
    g_iconRecord.store(0);
    g_viewRecord.store(0);
    g_ours.clear();
    if (!g_want && g_shown) {
        for (const Cover& c : g_covers)
            if (c.tex && c.hash == *g_shown) {
                Want w;
                w.cover = true;
                w.hash = c.hash;
                w.px.resize(PIXELS);
                std::memcpy(w.px.data(), reinterpret_cast<const void*>(c.buf), PIXELS);
                g_want = std::move(w);
                break;
            }
    }
    g_shown.reset();
    g_coverShown.store(false);
    for (Cover& c : g_covers) {
        c.hash = 0;
        c.tex = 0;
    }
}

// Why the game let go of our texture, if it did (empty: it did not).
std::string LetGo(uptr published, uptr ne, uptr cur, uptr icon) {
    char b[96];
    if (!published) return {};
    if (!ne) return "The Vault's slot was released";
    if (ne != published) {
        std::snprintf(b, sizeof(b), "The Vault's icon moved to another slot entry");
        return b;
    }
    if (cur != icon) return "the game put a texture of its own in the slot";
    return {};
}

bool LoadIconPixels(std::vector<u8>* px, const char** source) {
    if (!g_dataDir.empty()) {
        std::vector<u8> data;
        if (ReadFileBytes(g_dataDir + L"\\icon_rgba.bin", PIXELS * 2, &data)) {
            if (data.size() == PIXELS) {
                *px = std::move(data);
                *source = "icon_rgba.bin";
                return true;
            }
            Log("icon: icon_rgba.bin has %zu bytes, want %zu; using the built-in icon", data.size(), PIXELS);
        }
    }
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&LoadIconPixels), &m);
    HRSRC r = m ? FindResourceW(m, L"SPOTIFY_TILE", MAKEINTRESOURCEW(10)) : nullptr;
    HGLOBAL h = r ? LoadResource(m, r) : nullptr;
    const void* bytes = h ? LockResource(h) : nullptr;
    const DWORD size = r ? SizeofResource(m, r) : 0;
    if (!bytes || !size) {
        Log("icon: built-in icon resource missing");
        return false;
    }
    std::string why;
    if (!DecodeSquare(bytes, size, false, px, &why)) {
        Log("icon: built-in icon: %s", why.c_str());
        return false;
    }
    *source = "built-in";
    return true;
}

}  // namespace

void IconReset(bool albumArt, const std::wstring& dataDir) {
    g_albumArt = albumArt;
    g_dataDir = dataDir;
    g_tex = 0;
    g_iconTex = 0;
    g_iconRecord = 0;
    g_viewRecord = 0;
    g_iconBuf = 0;
    g_slotEntry = 0;
    g_oldTex = 0;
    g_oldRowIcon = 0;
    g_ours.clear();
    g_want.reset();
    g_shown.reset();
    g_coverShown = false;
    for (Cover& c : g_covers) {   // buffers from a previous Start in this load are kept for reuse
        c.hash = 0;
        c.tex = 0;
    }
    g_artAt = 0;
    g_tries = -1;
    g_seenSeq = 0;
    g_curPath.clear();
    g_emptySince = 0;
    {
        std::lock_guard<std::mutex> lock(g_coverMu);
        if (g_coverSeq) g_seenSeq = g_coverSeq - 1;   // a cover asked for before Start is read once ready
    }
}

bool IconReady(uptr image) { return Q(image + G_SLOTS) != 0; }

int IconInstall(uptr image, uptr r) {
    if (!r) return 2;
    if (g_iconBuf.load()) return 0;
    std::vector<u8> px;
    const char* source = "";
    if (!LoadIconPixels(&px, &source)) return 3;
    TlsReady(image);
    // our row must exist before anything is made, so a failed try leaves nothing behind
    const uptr row = FindRow(r, RC_HASH);
    if (!row) {
        Log("icon: our UI row not found");
        return 8;
    }
    const uptr buf = reinterpret_cast<uptr>(VirtualAlloc(nullptr, BUF_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!buf) return 4;
    std::memcpy(reinterpret_cast<void*>(buf), px.data(), PIXELS);
    // the D3D description the title derives: word 11 is the layout; 0x100 = linear rows
    alignas(16) u32 d3d[SPARE / 4] = {};
    alignas(16) u8 desc[SPARE] = {};
    std::memcpy(desc, DESC, sizeof(DESC));
    const u64 a[4] = {reinterpret_cast<u64>(d3d), reinterpret_cast<u64>(desc), BIND, 1};
    if (!SafeCall(image + FN_D3D_DESC, a, 4, nullptr)) {
        Log("icon: tex_desc_to_d3d_desc FAULTED; no icon");
        return 9;
    }
    for (std::size_t i = 16; i < SPARE / 4; ++i)
        if (d3d[i]) {
            Log("icon: d3d desc has words written past its first 16 (word %zu); kept inside the spare room", i);
            break;
        }
    SpareUsed("desc (d3d)", desc, sizeof(DESC));
    if (d3d[11] != 0x100) {
        Log("icon: layout word is %x, not 0x100 (linear); no icon", d3d[11]);
        return 9;
    }
    g_iconBuf.store(buf);
    const uptr old = Q(row + 8);
    if (old != VAULT_ICON_KEY) g_oldRowIcon.store(old);
    WQ(row + 8, VAULT_ICON_KEY);
    SetChanged(r);
    Log("icon: %s pixels ready; our row's icon key -> The Vault's", source);
    IconKeep(image);
    if (!g_slotEntry.load()) Log("icon: The Vault's icon not loaded yet; ours goes in once the wheel shows it");
    return 0;
}

void IconKeep(uptr image) {
    if (!g_iconBuf.load()) return;
    TlsReady(image);
    // checked before anything goes through our texture, which may be freed once the game has let go of it
    const uptr ne = VaultEntry(image);
    const uptr cur = ne ? Q(ne) : 0;
    const uptr e = g_slotEntry.load();
    const std::string why = LetGo(e, ne, cur, g_iconTex.load());
    if (!why.empty()) {
        ForgetTextures();
        Log("icon: %s; a new texture goes in once the icon is loaded again", why.c_str());
        return;
    }
    if (!ne) return;
    if (!g_iconTex.load()) {
        // made only now, once the game's own slot has finished loading
        const uptr buf = g_iconBuf.load();
        const uptr t = CreateOver(image, buf);
        if (!t) {
            Log("icon: texture creation failed after the wheel loaded; icon off");
            g_iconBuf.store(0);
            return;
        }
        const uptr record = ViewRecord(t);
        if (!record) {
            Log("icon: base texture view not ready; icon off");
            g_iconBuf.store(0);
            return;
        }
        g_iconRecord.store(record);
        g_viewRecord.store(record);
        g_iconTex.store(t);
        g_tex.store(t);
        g_artAt = GetTickCount64();   // the base goes up by itself first; a queued cover follows a tick later
        Log("icon: wheel loaded; our texture made");
    }
    Art(image);
    const uptr content = g_tex.load();
    const uptr t = g_iconTex.load();
    const uptr record = content == t ? g_iconRecord.load() : ViewRecord(content);
    const uptr left = g_viewRecord.load();
    if (left) {
        const uptr now = SteerView(Q(t + 0x28), left, record);
        g_viewRecord.store(now);
        if (!now) Log("icon: our texture's view changed under us; not writing to it again");
    }
    if (!e) {
        if (!Ours(cur)) g_oldTex.store(cur);
        g_slotEntry.store(ne);
        WQ(ne, t);
        Log("icon: The Vault's slot -> our texture");
    }
}

void IconSetCover(const std::wstring& path) {
    std::lock_guard<std::mutex> lock(g_coverMu);
    g_coverPath = path;
    ++g_coverSeq;
}

void IconCoverTick() {
    if (!g_albumArt || !g_iconTex.load()) return;
    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(g_coverMu);
        if (g_coverSeq != g_seenSeq) {
            g_seenSeq = g_coverSeq;
            g_curPath = g_coverPath;
            g_tries = g_curPath.empty() ? -1 : 0;
            g_nextTry = now;
            g_emptySince = g_curPath.empty() ? now : 0;
        }
    }
    if (g_curPath.empty()) {
        // a song without a cover (or one not saved yet): the Spotify icon after 2 s
        if (g_emptySince && now - g_emptySince >= 2000) {
            g_emptySince = 0;
            if (ArtTarget()) ShowArt(std::nullopt);
        }
        return;
    }
    if (g_tries < 0 || now < g_nextTry) return;
    std::vector<u8> bytes, px;
    std::string why = "file not readable";
    if (ReadFileBytes(g_curPath, 16u << 20, &bytes) && DecodeSquare(bytes.data(), bytes.size(), true, &px, &why)) {
        g_tries = -1;
        const u64 h = PixelHash(px);
        if (ArtTarget() != std::optional<u64>(h)) ShowArt(std::make_pair(h, std::move(px)));
        return;
    }
    if (++g_tries >= 5) {   // the file may have been mid-write: a few tries, then the Spotify icon
        g_tries = -1;
        if (why != g_lastErr) {
            Log("icon: cover not read: %s", why.c_str());
            g_lastErr = why;
        }
        if (ArtTarget()) ShowArt(std::nullopt);
    } else {
        g_nextTry = now + 300;
    }
}

void IconRemove(uptr image) {
    if (!g_tex.load() && !g_slotEntry.load() && !g_oldRowIcon.load()) return;
    const uptr display = g_iconTex.load();
    if (display) SteerView(Q(display + 0x28), g_viewRecord.load(), g_iconRecord.load());
    const uptr e = g_slotEntry.exchange(0);
    if (e) {
        // only while the slot still is The Vault's and holds ours: never a stale texture into a slot the game reused
        if (VaultEntry(image) == e && Q(e) == display) WQ(e, g_oldTex.load());
        else Log("icon: The Vault's slot changed since the last check; left to the game");
    }
    const uptr r = RadioObject(image);
    const uptr old = g_oldRowIcon.exchange(0);
    if (r && old) {
        if (const uptr row = FindRow(r, RC_HASH)) {
            WQ(row + 8, old);
            SetChanged(r);
        }
    }
    g_iconBuf.store(0);
    g_iconTex.store(0);
    g_tex.store(0);
    Log("icon: removed (slot and row icon restored)");
}

std::string IconStatus() {
    const char* s = !g_iconBuf.load() ? "off" : !g_iconTex.load() ? "waiting" : g_slotEntry.load() ? "in slot" : "made";
    char b[96];
    std::snprintf(b, sizeof(b), "icon %s, art %s%s, covers %d", s, g_albumArt ? "on" : "off",
                  g_coverShown.load() ? " (cover shown)" : "", g_coverCount.load());
    return b;
}

}  // namespace sr::station::detail
