// The station's name and the current song on the wheel, in the game's text (songs.rs, and the name as our own key).
//
// The wheel's script asks two helpers for the playing song's text keys (title image+0x4c0bbd0, artist image+0x4c0bd00,
// `(16-byte entity handle*) -> u32 key`). While the player's radio is tuned to our clone they answer our keys; the text
// lookup (image+0x37580d0 `(ctx, key, flag, out) -> text object`) answers our keys with our text objects {vtable of a
// real text object, char*}. The wheel fetches a song's text only when the key changes, so each song gets its own key:
// base + generation % 64, and the lookup accepts all 64 keys of each range.
//
// Changes from the reference:
// - Each generation writes a fresh cell (16 cells, each with its own two text objects and buffers) and only then
//   publishes the new generation, so the wheel never sees half-written text.
// - The station name: our UI row gets a key of its own (joaat("vi_spotify_station")), answered here like the song
//   keys. The reference overwrote The Vault's text pointer instead (station.cpp keeps that as the fallback).
// - The vtable for our text objects: the reference copied it from The Vault's text object; here it is also learned
//   from what the game's own lookup returns (the same kind of object), so the own-key method needs no memory scan.
// - Every hook counts its calls in flight; TextRemove waits for them, and the thunks run the original afterwards.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <mutex>

#include "st_core.hpp"

namespace sr::station::detail {
namespace {

constexpr u32 NKEYS = 64;
constexpr u32 NCELLS = 16;   // NKEYS is a multiple: key offset % NCELLS == generation % NCELLS
constexpr std::size_t BUF_MAX = 0x200;
constexpr std::size_t NAME_BUF = 0x100;
// the text data page (never freed: the wheel may hold our objects; a hot reload adopts it through the clone page)
constexpr uptr TX_MAGIC = 0x000;      // "VISRTX01"
constexpr uptr TX_GEN = 0x008;        // u32
constexpr uptr TX_VT = 0x010;         // u64 the text object vtable in use
constexpr uptr TX_NAMEOBJ = 0x020;    // {vtable, char*}
constexpr uptr TX_NAMEBUF = 0x040;    // two buffers of NAME_BUF: the name is swapped in, never rewritten in place
constexpr uptr TX_CELLS = 0x400;      // NCELLS x {title obj, artist obj}, 0x20 each (zero past the 16 used)
constexpr uptr TX_BUFS = 0x800;       // NCELLS x {title BUF_MAX, artist BUF_MAX}
constexpr std::size_t TX_SIZE = 0x5000;
constexpr u64 TX_MAGIC_V = 0x3130585452534956ull;   // "VISRTX01"

using KeyFn = u32 (*)(uptr);
using ResolveFn = uptr (*)(uptr, u32, uptr, uptr);

std::atomic<uptr> g_origTitle{0}, g_origArtist{0}, g_origResolve{0};
std::atomic<int> g_inflight[3];
std::atomic<uptr> g_data{0};
std::atomic<u64> g_vt{0};
std::atomic<bool> g_songsOn{false}, g_answerName{false}, g_hooksOn{false};
std::atomic<u64> g_nameReqs{0}, g_songReqsTuned{0}, g_resolveCalls{0}, g_early{0};
std::atomic<u32> g_earlyState{0};
u32 g_tk = 0, g_ak = 0, g_nk = 0;   // set before the hooks go in, read-only after

Detour g_det[3];   // resolve, title, artist
std::mutex g_mu;   // SetSong / SetName / install
std::string g_title = "Spotify", g_artist, g_name = "Spotify";
bool g_songDirty = false;

// learning the text object vtable from the game's own answers
std::atomic_flag g_learnBusy = ATOMIC_FLAG_INIT;
struct Cand {
    u64 vt;
    u32 n;
};
Cand g_cand[4] = {};

struct InFlight {
    int i;
    explicit InFlight(int k) : i(k) { g_inflight[i].fetch_add(1, std::memory_order_acq_rel); }
    ~InFlight() { g_inflight[i].fetch_sub(1, std::memory_order_acq_rel); }
    InFlight(const InFlight&) = delete;
    InFlight& operator=(const InFlight&) = delete;
};

uptr TitleBuf(uptr data, u32 cell) { return data + TX_BUFS + cell * 2 * BUF_MAX; }
uptr ArtistBuf(uptr data, u32 cell) { return TitleBuf(data, cell) + BUF_MAX; }
uptr TitleObj(uptr data, u32 cell) { return data + TX_CELLS + cell * 0x40; }
uptr ArtistObj(uptr data, u32 cell) { return TitleObj(data, cell) + 0x20; }

u32 Gen(uptr data) { return *reinterpret_cast<volatile u32*>(data + TX_GEN); }

// UTF-8, cut to fit at a character boundary, NUL-filled to the end.
void WriteText(uptr buf, std::size_t cap, const std::string& s) {
    std::size_t n = s.size() < cap - 1 ? s.size() : cap - 1;
    while (n > 0 && n < s.size() && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    char* p = reinterpret_cast<char*>(buf);
    std::memcpy(p, s.data(), n);
    std::memset(p + n, 0, cap - n);
}

bool InImage(u64 v) {
    const uptr image = g_image.load(std::memory_order_relaxed);
    const std::size_t size = g_imageSize.load(std::memory_order_relaxed);
    return image && v >= image && v < image + size;
}

// Every text object of ours gets the vtable, then it is published (the hooks answer only once it is there).
void ApplyVtable(uptr data, u64 vt) {
    for (u32 c = 0; c < NCELLS; ++c) {
        *reinterpret_cast<volatile u64*>(TitleObj(data, c)) = vt;
        *reinterpret_cast<volatile u64*>(ArtistObj(data, c)) = vt;
    }
    *reinterpret_cast<volatile u64*>(data + TX_NAMEOBJ) = vt;
    *reinterpret_cast<volatile u64*>(data + TX_VT) = vt;
    g_vt.store(vt, std::memory_order_release);
}

// A lookup result that looks like a text object {vtable in the image, char* to readable memory}: counted per vtable;
// the first seen 8 times is taken.
void Learn(uptr obj) {
    if (!PtrOk(obj) || (obj & 7) != 0) return;
    const u64 vt = Q(obj);
    if ((vt & 7) != 0 || !InImage(vt)) return;
    const u64 sp = Q(obj + 8);
    char c = 0;
    if (!PtrOk(sp) || !ReadMem(sp, &c, 1)) return;
    if (g_learnBusy.test_and_set(std::memory_order_acquire)) return;
    Cand* slot = nullptr;
    for (Cand& k : g_cand) {
        if (k.vt == vt) { slot = &k; break; }
        if (!slot && k.vt == 0) slot = &k;
    }
    if (slot) {
        slot->vt = vt;
        if (++slot->n >= 8 && g_vt.load() == 0) {
            const uptr data = g_data.load();
            if (data) ApplyVtable(data, vt);
        }
    }
    g_learnBusy.clear(std::memory_order_release);
}

u32 SongKey(u32 gameKey, u32 base) {
    const uptr data = g_data.load(std::memory_order_acquire);
    if (!data || !g_songsOn.load(std::memory_order_relaxed) || g_vt.load(std::memory_order_acquire) == 0) return gameKey;
    u32 st = 2;
    if (!OursTuned(&st)) return gameKey;
    g_songReqsTuned.fetch_add(1, std::memory_order_relaxed);
    if (st != 2) {
        g_early.fetch_add(1, std::memory_order_relaxed);
        g_earlyState.store(st, std::memory_order_relaxed);
    }
    return base + Gen(data) % NKEYS;
}

u32 TitleKeyHook(uptr handle) {
    InFlight f(1);
    const u32 k = reinterpret_cast<KeyFn>(g_origTitle.load(std::memory_order_acquire))(handle);
    return SongKey(k, g_tk);
}

u32 ArtistKeyHook(uptr handle) {
    InFlight f(2);
    const u32 k = reinterpret_cast<KeyFn>(g_origArtist.load(std::memory_order_acquire))(handle);
    return SongKey(k, g_ak);
}

uptr ResolveHook(uptr ctx, u32 key, uptr flag, uptr out) {
    InFlight f(0);
    g_resolveCalls.fetch_add(1, std::memory_order_relaxed);
    const uptr data = g_data.load(std::memory_order_acquire);
    const u64 vt = g_vt.load(std::memory_order_acquire);
    if (data && vt) {
        if (key - g_tk < NKEYS) return TitleObj(data, (key - g_tk) % NCELLS);
        if (key - g_ak < NKEYS) return ArtistObj(data, (key - g_ak) % NCELLS);
    }
    if (key == g_nk) {
        g_nameReqs.fetch_add(1, std::memory_order_relaxed);
        if (data && vt && g_answerName.load(std::memory_order_acquire)) return data + TX_NAMEOBJ;
    }
    const uptr res = reinterpret_cast<ResolveFn>(g_origResolve.load(std::memory_order_acquire))(ctx, key, flag, out);
    if (vt == 0) Learn(res);
    return res;
}

// under g_mu
void WriteSongLocked(uptr data) {
    const u32 next = Gen(data) + 1;
    const u32 cell = next % NCELLS;
    WriteText(TitleBuf(data, cell), BUF_MAX, g_title);
    WriteText(ArtistBuf(data, cell), BUF_MAX, g_artist);
    MemoryBarrier();
    InterlockedExchange(reinterpret_cast<volatile LONG*>(data + TX_GEN), static_cast<LONG>(next));
    g_songDirty = false;
}

void WriteNameLocked(uptr data) {
    const uptr cur = Q(data + TX_NAMEOBJ + 8);
    const uptr buf = cur == data + TX_NAMEBUF ? data + TX_NAMEBUF + NAME_BUF : data + TX_NAMEBUF;
    WriteText(buf, NAME_BUF, g_name);
    MemoryBarrier();
    *reinterpret_cast<volatile u64*>(data + TX_NAMEOBJ + 8) = buf;
}

uptr NewDataPage() {
    const uptr p = reinterpret_cast<uptr>(VirtualAlloc(nullptr, TX_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!p) return 0;
    for (u32 c = 0; c < NCELLS; ++c) {
        *reinterpret_cast<u64*>(TitleObj(p, c) + 8) = TitleBuf(p, c);
        *reinterpret_cast<u64*>(ArtistObj(p, c) + 8) = ArtistBuf(p, c);
    }
    *reinterpret_cast<u64*>(p + TX_NAMEOBJ + 8) = p + TX_NAMEBUF;
    WriteText(TitleBuf(p, 0), BUF_MAX, "Spotify");
    *reinterpret_cast<u64*>(p + TX_MAGIC) = TX_MAGIC_V;
    return p;
}

}  // namespace

u32 Joaat(const char* s) {
    u32 h = 0;
    for (; *s; ++s) {
        unsigned char c = static_cast<unsigned char>(*s);
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        h += c;
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    return h + (h << 15);
}

bool TextInstall(uptr image, uptr clone) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_hooksOn.load()) return true;
    g_tk = Joaat("vi_spotify_song_title");
    g_ak = Joaat("vi_spotify_song_artist");
    g_nk = Joaat("vi_spotify_station");
    for (auto& c : g_cand) c = Cand{};
    // the data page: the one an earlier load made (its generation goes on, so no key the wheel holds is reused)
    uptr data = 0;
    const uptr prev = Q(clone + CS_TEXT);
    if (Q(clone + CS_MAGIC) == CS_MAGIC_V && PtrOk(prev) && Readable(prev, TX_SIZE) && Q(prev + TX_MAGIC) == TX_MAGIC_V) {
        data = prev;
        Log("text: data page %llx adopted (generation %u)", static_cast<unsigned long long>(data), Gen(data));
    } else {
        data = NewDataPage();
        if (!data) {
            Log("text: VirtualAlloc failed; no song text or name");
            return false;
        }
        WQ(clone + CS_TEXT, data);
    }
    const u64 vt = Q(data + TX_VT);
    if (vt && InImage(vt)) ApplyVtable(data, vt);
    else g_vt.store(0);
    g_data.store(data, std::memory_order_release);
    WriteNameLocked(data);
    if (g_songDirty) WriteSongLocked(data);

    const uptr page = NearPage(image);
    if (!page) {
        Log("text: no free page near the image; no song text or name hooks");
        return false;
    }
    uptr at = page;
    std::string why;
    // the lookup first: our keys must resolve before the helpers hand them out
    if (!DetourInstall(&at, image + FN_TEXT_RESOLVE, PRO_RESOLVE, sizeof(PRO_RESOLVE),
                       reinterpret_cast<const void*>(&ResolveHook), &g_origResolve, &g_det[0], &why)) {
        Log("text: text lookup (image+%llx) not hooked: %s; no song text, own-key name off",
            static_cast<unsigned long long>(FN_TEXT_RESOLVE), why.c_str());
        return false;
    }
    g_hooksOn.store(true);
    bool songs = true;
    if (!DetourInstall(&at, image + FN_TITLE_KEY, PRO_KEY, sizeof(PRO_KEY), reinterpret_cast<const void*>(&TitleKeyHook),
                       &g_origTitle, &g_det[1], &why)) {
        Log("text: title key helper not hooked: %s; no song text", why.c_str());
        songs = false;
    } else if (!DetourInstall(&at, image + FN_ARTIST_KEY, PRO_KEY, sizeof(PRO_KEY),
                              reinterpret_cast<const void*>(&ArtistKeyHook), &g_origArtist, &g_det[2], &why)) {
        Log("text: artist key helper not hooked: %s; no song text", why.c_str());
        DetourRemove(&g_det[1]);
        songs = false;
    }
    g_songsOn.store(songs);
    Log("text: hooks in (lookup%s); keys title %08x+0..63 artist %08x+0..63 name %08x; text object vtable %s",
        songs ? ", title, artist" : " only", g_tk, g_ak, g_nk,
        g_vt.load() ? "known" : "not known yet (learned from the game's own lookups)");
    return true;
}

void TextRemove() {
    g_answerName.store(false);
    g_songsOn.store(false);
    if (!g_hooksOn.exchange(false)) return;
    int restored = 0;
    for (int i = 2; i >= 0; --i)
        if (g_det[i].on && DetourRemove(&g_det[i])) ++restored;
    // calls inside our hooks: wait for them to leave (then once more for one that took the jump just before)
    for (int pass = 0; pass < 2; ++pass) {
        const ULONGLONG t0 = GetTickCount64();
        while (GetTickCount64() - t0 < 2000 &&
               (g_inflight[0].load() || g_inflight[1].load() || g_inflight[2].load()))
            Sleep(1);
        Sleep(pass == 0 ? 30 : 10);
    }
    const int left = g_inflight[0].load() + g_inflight[1].load() + g_inflight[2].load();
    Log("text: %d hooks removed%s (lookups %llu, name key asked %llu, song keys while tuned %llu)", restored,
        left ? ", CALLS STILL IN FLIGHT" : "", static_cast<unsigned long long>(g_resolveCalls.load()),
        static_cast<unsigned long long>(g_nameReqs.load()), static_cast<unsigned long long>(g_songReqsTuned.load()));
}

bool TextHooksOn() { return g_hooksOn.load(); }
bool TextModelKnown() { return g_vt.load() != 0; }

void TextSetModel(u64 vt) {
    std::lock_guard<std::mutex> lock(g_mu);
    const uptr data = g_data.load();
    if (!data || !InImage(vt) || g_vt.load() == vt) return;
    ApplyVtable(data, vt);
}

void TextSetName(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_mu);
    g_name = name;
    if (const uptr data = g_data.load()) WriteNameLocked(data);
}

void TextSetSong(const std::string& title, const std::string& artist) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (title == g_title && artist == g_artist) return;
    g_title = title;
    g_artist = artist;
    g_songDirty = true;
    if (const uptr data = g_data.load()) WriteSongLocked(data);
}

void TextAnswerName(bool on) { g_answerName.store(on); }
u32 TextNameKey() { return g_nk ? g_nk : Joaat("vi_spotify_station"); }
u64 TextNameRequests() { return g_nameReqs.load(); }
u64 TextSongRequestsTuned() { return g_songReqsTuned.load(); }

std::string TextStatus() {
    char b[256];
    const uptr data = g_data.load();
    std::snprintf(b, sizeof(b), "text %s%s vt=%s gen=%u lookups=%llu nameAsked=%llu songKeys=%llu early=%llu",
                  g_hooksOn.load() ? "on" : "off", g_songsOn.load() ? "+songs" : "", g_vt.load() ? "ok" : "unknown",
                  data ? Gen(data) : 0u, static_cast<unsigned long long>(g_resolveCalls.load()),
                  static_cast<unsigned long long>(g_nameReqs.load()),
                  static_cast<unsigned long long>(g_songReqsTuned.load()),
                  static_cast<unsigned long long>(g_early.load()));
    return b;
}

}  // namespace sr::station::detail
