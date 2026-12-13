#include "player_ui.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include <shadcn_vi/shadcn_vi.hpp>

// The layout below draws with shadcn-vi only, so shadcn-vi's preview tool can compile it on its own
// (SR_UI_LAYOUT_ONLY) and render the panel without the game. The game side follows it.
// Style: Apple's Now Playing (Control Center / lock screen): a frosted material, monochrome controls.
namespace sr::ui::layout {

// Measured on the game's radio list at 16:9, in px of a 1920x1080 screen (origin top left).
constexpr float kTileX = 0.752f * 1920, kTileTop = 0.035f * 1080, kTileH = 0.098f * 1080;   // beside "Shift TURN OFF"
constexpr float kCenterX = 960;       // the list's centre line (station name)
constexpr float kNameY = 0.184f * 1080;
constexpr float kPanelY = 320;        // 0.296: under the game's SPOTIFY / title / artist lines (they end at ~295)
constexpr float kPanelW = 420, kPad = 24, kArt = 72, kRadius = 24;
constexpr sv::Color kSpotify = sv::Rgb(0x1ED760);

constexpr sv::Color White(float a) { return sv::Alpha(0xFFFFFFFFu, a); }
constexpr sv::Type kTitle{17, 22, sv::font::Bold}, kArtist{16, 21, sv::font::Regular}, kAlbum{13, 18, sv::font::Regular};
constexpr sv::Type kSmall{12, 16, sv::font::Regular};

struct Art {
    sv::Texture cover;   // the song's album art (may be missing)
    sv::Texture tile;    // the Spotify tile
    sv::Color tint = 0;  // the cover's average colour (0: none): tints the material
};

// Animated state the game side keeps.
struct Motion {
    float artScale = 1;                 // the cover shrinks to 0.92 while paused
    float pulse[kControlCount] = {};    // 0..1: a key just pressed that control (a tap)
    float hints = 0;                    // 0..1: the key hints below the panel
};

inline std::string Upper(std::string s) {
    for (char& c : s)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return s;
}

inline std::string Time(std::int64_t ms) {
    if (ms < 0) ms = 0;
    const std::int64_t s = ms / 1000;
    char b[16];
    std::snprintf(b, sizeof(b), "%lld:%02lld", static_cast<long long>(s / 60), static_cast<long long>(s % 60));
    return b;
}

// The game's own text sizes (scale of a line in Bahnschrift) as a shadcn-vi Type.
constexpr sv::Type GameType(float scale) {
    return {scale * 0.06f * 1080 / sv::kFontLine[sv::font::Display], scale * 0.06f * 1080, sv::font::Display};
}

inline sv::MaterialProps PanelMaterial(const Art& art, float radius) {
    sv::MaterialProps m;
    m.radius = radius;
    m.tint = art.tint;
    m.tintAmount = 0.2f;
    return m;
}

// Stand-ins for a game build without our station on its wheel: the tile beside the list, the name lines.
inline void Tile(sv::Ui& ui, const Art& art, float selected) {
    ui.DrawImage(art.tile, {kTileX, kTileTop, kTileH, kTileH}, sv::Alpha(0xFFFFFFFFu, 0.72f + 0.28f * selected));
    if (selected > 0) ui.FillRect({kTileX, kTileTop + kTileH + 6, kTileH, 4}, sv::Alpha(kSpotify, selected));
}

inline void Name(sv::Ui& ui, const Frame& f) {
    const media::Track& t = *f.track;
    const float maxW = 0.30f * 1920;
    ui.DrawText(Upper(f.stationName), kCenterX, kNameY, GameType(0.46f), 0xFFFFFFFFu, sv::Align::Center);
    ui.DrawText(ui.Truncate(Upper(t.title), maxW, GameType(0.38f)), kCenterX, kNameY + 33, GameType(0.38f),
                0xFFFFFFFFu, sv::Align::Center);
    ui.DrawText(ui.Truncate(Upper(t.artist), maxW, GameType(0.38f)), kCenterX, kNameY + 62, GameType(0.38f),
                0xFFFFFFFFu, sv::Align::Center);
}

// What shows just outside the artwork's corners, opaque: the material over a mid-grey (blurred) scene, darkened by
// the artwork's shadow. The engine cannot clip, so the corners are painted in this (see shadcn-vi's CornerMask).
inline sv::Color BehindArt(const sv::MaterialProps& m) {
    const sv::Color fill = sv::MaterialFill(m);
    sv::Color out = 0xFFu;
    for (int sh = 8; sh <= 24; sh += 8) {
        const float c = static_cast<float>((fill >> sh) & 0xFF);
        const float v = (m.opacity * c + (1 - m.opacity) * 100.0f) * 0.70f;
        out |= static_cast<std::uint32_t>(std::clamp(v, 0.0f, 255.0f)) << sh;
    }
    return out;
}

// Artwork with rounded corners and a soft shadow, scaled about its centre.
inline void Artwork(sv::Ui& ui, sv::Rect box, float scale, float radius, const Art& art, sv::Color behind) {
    const float s = std::round(box.w * scale);
    const sv::Rect r{std::round(box.CenterX() - s / 2), std::round(box.CenterY() - s / 2), s, s};
    ui.Shadow(r, 3, 14, 0.30f);
    if (art.cover.ok) {
        ui.DrawImage(art.cover, r);
        ui.CornerMask(r, radius, behind);
    } else {   // no art: a soft square with a music note
        ui.RoundedRect(r, radius, White(0.12f));
        ui.Icon("music", r, std::round(s * 0.42f / 4) * 4, White(0.55f));
    }
}

// A glyph button with no background: pulses (scales to 0.92 with a soft round highlight) when its key is pressed.
inline void Glyph(sv::Ui& ui, sv::Vec2 c, std::string_view icon, float size, sv::Color color, float pulse,
                  float halo) {
    const float p = std::clamp(pulse, 0.0f, 1.0f);
    if (p > 0) sv::Dot(ui, c, halo, White(0.14f * p));
    ui.Icon(icon, {c.x - size, c.y - size, 2 * size, 2 * size}, size * (1 - 0.08f * p), color);
}

// Shuffle / repeat: smaller, white 55% when off; white on a rounded-square highlight when on.
inline void Toggle(sv::Ui& ui, sv::Vec2 c, std::string_view icon, bool on, bool usable, float pulse) {
    sv::ScopedOpacity fade(ui, usable ? 1.0f : 0.35f);
    const float p = std::clamp(pulse, 0.0f, 1.0f), k = 1 - 0.08f * p;
    if (on || p > 0) {
        const float s = std::round(34 * k);
        const sv::Rect r{std::round(c.x - s / 2), std::round(c.y - s / 2), s, s};
        ui.RoundedRect(r, 8, White(on ? 0.16f + 0.08f * p : 0.14f * p));
    }
    ui.Icon(icon, {c.x - 20, c.y - 20, 40, 40}, 20 * k, on ? White(1) : White(0.55f));
}

// A thin monochrome scrubber: white 20% track, white 85% fill, no thumb at rest.
inline void Scrubber(sv::Ui& ui, sv::Rect r, float value) {
    sv::SliderProps p;
    p.thumb = false;
    p.trackHeight = 4;
    p.track = White(0.20f);
    p.range = White(0.85f);
    sv::Slider(ui, r, value, p);
}

inline float PanelHeight(const media::Track& t) {
    return kPad + kArt + 22 + (t.durationMs > 0 ? 4 + 6 + 16 + 14 : 0) + 44 + 18 + 16 + kPad;
}

// The player under the game's station lines. `a` 0..1 fades it in and lifts it into place.
inline sv::Rect Panel(sv::Ui& ui, const Frame& f, const Keys& keys, float a, std::uint64_t nowMs, const Art& art,
                      const Motion& m) {
    const media::Track& t = *f.track;
    const sv::Rect card{kCenterX - kPanelW / 2, std::round(kPanelY + (1 - a) * 10), kPanelW, PanelHeight(t)};
    sv::ScopedOpacity fade(ui, a);
    const sv::MaterialProps mat = PanelMaterial(art, kRadius);
    sv::Material(ui, card, mat);
    const sv::Color behind = BehindArt(mat);

    sv::Rect c = card.Inset(kPad);

    // Header: artwork, title, artist (and the album when it fits).
    sv::Rect head = c.CutTop(kArt);
    Artwork(ui, head.CutLeft(kArt), m.artScale, 10, art, behind);
    head.CutLeft(16);
    const bool album = !t.album.empty() && ui.TextWidth(t.album, kAlbum) <= head.w;
    const float block = kTitle.lineHeight + kArtist.lineHeight + (album ? kAlbum.lineHeight + 2 : 0);
    float ty = std::round(head.CenterY() - block / 2);
    sv::Text(ui, {head.x, ty}, t.title.empty() ? std::string("Not Playing") : t.title,
             {kTitle, White(1), sv::Align::Left, head.w});
    ty += kTitle.lineHeight;
    sv::Text(ui, {head.x, ty}, t.artist, {kArtist, White(0.60f), sv::Align::Left, head.w});
    ty += kArtist.lineHeight + 2;
    if (album) sv::Text(ui, {head.x, ty}, t.album, {kAlbum, White(0.40f), sv::Align::Left, head.w});
    c.CutTop(22);

    // Scrubber: elapsed under its left end, the time left ("-0:42") under its right end.
    if (t.durationMs > 0) {
        const std::int64_t pos = t.PositionNow(nowMs);
        Scrubber(ui, c.CutTop(4), static_cast<float>(pos) / static_cast<float>(t.durationMs));
        c.CutTop(6);
        const sv::Rect times = c.CutTop(16);
        sv::Text(ui, {times.x, times.y}, Time(pos), {kSmall, White(0.50f)});
        sv::Text(ui, {times.Right(), times.y}, "-" + Time(t.durationMs - pos), {kSmall, White(0.50f), sv::Align::Right});
        c.CutTop(14);
    }

    // Transport: backward, play / pause, forward centred; shuffle and repeat at the row's ends.
    const sv::Rect row = c.CutTop(44);
    const float cy = row.CenterY(), cx = card.CenterX();
    const auto& P = m.pulse;
    Glyph(ui, {cx - 80, cy}, "backward-fill", 32, White(0.92f), P[static_cast<int>(Control::Previous)], 52);
    Glyph(ui, {cx, cy}, t.playing ? "pause-fill" : "play-fill", 34, White(1), P[static_cast<int>(Control::PlayPause)], 58);
    Glyph(ui, {cx + 80, cy}, "forward-fill", 32, White(0.92f), P[static_cast<int>(Control::Next)], 52);
    Toggle(ui, {row.x + 17, cy}, "shuffle", t.shuffle, t.canShuffle, P[static_cast<int>(Control::Shuffle)]);
    Toggle(ui, {row.Right() - 17, cy}, t.repeat == 1 ? "repeat-1" : "repeat", t.repeat != 0, t.canRepeat,
           P[static_cast<int>(Control::Repeat)]);
    c.CutTop(18);

    // Volume: speaker, a thin slider, speaker with waves.
    sv::Rect vol = c.CutTop(16);
    const float pd = P[static_cast<int>(Control::VolumeDown)], pu = P[static_cast<int>(Control::VolumeUp)];
    const sv::Rect lo = vol.CutLeft(16), hi = vol.CutRight(16);
    ui.Icon("speaker-fill", lo, 16 * (1 - 0.08f * pd), White(0.55f + 0.45f * pd));
    ui.Icon("speaker-wave-3-fill", hi, 16 * (1 - 0.08f * pu), White(0.55f + 0.45f * pu));
    Scrubber(ui, vol.Inset(12, 0, 12, 0), std::clamp(f.volume, 0.0f, 1.0f));

    // Key hints: a faint capsule under the panel, only while m.hints > 0 (it fades in on open and out after a
    // few seconds or the first key press).
    if (m.hints > 0.01f) {
        sv::ScopedOpacity hf(ui, m.hints);
        struct Hint {
            std::string_view k1, k2;
            const char* label;
        };
        const Hint hints[] = {{keys.prev, keys.next, "skip"},
                              {keys.playPause, {}, t.playing ? "pause" : "play"},
                              {keys.shuffle, {}, "shuffle"},
                              {keys.repeat, {}, "repeat"},
                              {keys.volDown, keys.volUp, "volume"}};
        const sv::Type kk = kSmall.Medium();
        auto keyText = [](const Hint& h) {
            std::string s(h.k1);
            if (!h.k2.empty()) (s += "  ") += h.k2;
            return s;
        };
        float w = 0;
        int n = 0;
        for (const Hint& h : hints) {
            if (h.k1.empty()) continue;
            w += ui.TextWidth(keyText(h), kk) + 6 + ui.TextWidth(h.label, kSmall) + (n++ ? 18 : 0);
        }
        const float hh = 28, hw = std::round(w + 28);
        const sv::Rect pill{std::round(cx - hw / 2), card.Bottom() + 12 - (1 - m.hints) * 4, hw, hh};
        sv::MaterialProps pm = PanelMaterial(art, hh / 2);
        pm.shadowExtent = 24;
        pm.shadowOffset = 4;
        pm.shadowStrength = 0.25f;
        sv::Material(ui, pill, pm);
        float x = pill.x + 14;
        for (const Hint& h : hints) {
            if (h.k1.empty()) continue;
            x = sv::Text(ui, {x, pill.y + 6}, keyText(h), {kk, White(0.85f)}).Right() + 6;
            x = sv::Text(ui, {x, pill.y + 6}, h.label, {kSmall, White(0.50f)}).Right() + 18;
        }
    }
    return card;
}

// The banner, top right: the same material, the cover, the title and the artist. Slides down and fades.
inline sv::Rect Toast(sv::Ui& ui, const media::Track& t, float presence, const Art& art) {
    if (presence <= 0) return {};
    constexpr float w = 360, h = 66, margin = 24, cover = 38;
    const sv::Rect r{1920 - margin - w, std::round(margin - (1 - presence) * 28), w, h};
    sv::ScopedOpacity fade(ui, presence);
    const sv::MaterialProps mat = PanelMaterial(art, 18);
    sv::Material(ui, r, mat);
    sv::Rect c = r.Inset(14);
    const sv::Color behind = BehindArt(mat);
    Artwork(ui, sv::AlignIn(c.CutLeft(cover), cover, cover, sv::Align::Left, sv::VAlign::Center), 1, 8, art, behind);
    c.CutLeft(12);
    constexpr sv::Type title{15, 20, sv::font::Bold}, artist{15, 20, sv::font::Regular};
    const float ty = std::round(c.CenterY() - 20);
    sv::Text(ui, {c.x, ty}, t.title, {title, White(1), sv::Align::Left, c.w});
    sv::Text(ui, {c.x, ty + 20}, t.artist, {artist, White(0.60f), sv::Align::Left, c.w});
    return r;
}

}  // namespace sr::ui::layout

#ifndef SR_UI_LAYOUT_ONLY

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <thread>

#include <shadcn_vi/backend_shvi.hpp>
#include <shadcn_vi/text_dwrite.hpp>

#pragma comment(lib, "windowscodecs.lib")

namespace sr::ui {
namespace {

using Clock = std::chrono::steady_clock;

sv::ShviBackend g_backend;
sv::Ui g_ui(g_backend, sv::Theme::Zinc());
sv::DWriteText g_text;   // titles the engine's fonts cannot draw (Japanese, Korean, Cyrillic, ...)
layout::Art g_art;
layout::Motion g_motion;
std::wstring g_artPath;
Keys g_keys;

// Panel and tile fade: 0 hidden .. 1 shown, eased toward the target each frame.
float g_panel = 0, g_tileSel = 0;
bool g_panelWanted = false;
sv::anim::FrameClock g_clock;
sv::anim::Tween g_artScale;
// Pulses: when each control's key was last pressed (set from Pressed, read on the same script fiber).
Clock::time_point g_pressedAt[kControlCount]{};
constexpr float kPulseMs = 170;
// Key hints: shown for a few seconds each time the panel opens, until the player has used a key.
bool g_hintsDone = false;
Clock::time_point g_hintsFrom{};
float g_hints = 0;
constexpr float kHintsMs = 4000;
// The cover's average colour, worked out on a worker thread (WIC) when the art changes.
std::atomic<std::uint32_t> g_tintGen{0}, g_tintResult{0};
float g_tintMix[3] = {0, 0, 0};
bool g_tintStarted = false;
// Toast
media::Track g_toast;
Clock::time_point g_toastAt{};
constexpr float kToastMs = 5000, kToastIn = 380, kToastOut = 300;

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

HMODULE ThisModule() {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ThisModule), &m);
    return m;
}

// Writes resource `name` to `path` unless a file of that size is there; loads it as a texture.
sv::Texture Load(const wchar_t* name, const std::wstring& dir) {
    sv::Texture t;
    HMODULE m = ThisModule();
    HRSRC r = FindResourceW(m, name, MAKEINTRESOURCEW(10));
    if (!r) return t;
    HGLOBAL h = LoadResource(m, r);
    const void* bytes = h ? LockResource(h) : nullptr;
    const DWORD size = SizeofResource(m, r);
    if (!bytes || !size) return t;
    std::wstring file = name;
    std::transform(file.begin(), file.end(), file.begin(), ::towlower);
    const std::wstring path = dir + L"\\" + file + L".png";
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) || fa.nFileSizeLow != size) {
        HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return t;
        DWORD wrote = 0;
        WriteFile(f, bytes, size, &wrote, nullptr);
        CloseHandle(f);
        if (wrote != size) return t;
    }
    return g_ui.LoadTexture(Narrow(path));
}

// The average colour of an image file (0xRRGGBBFF), 0 when it cannot be read. Decodes to 8x8 with WIC.
std::uint32_t AverageColor(const std::wstring& path) {
    using Microsoft::WRL::ComPtr;
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    std::uint32_t out = 0;
    {
        ComPtr<IWICImagingFactory> f;
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICBitmapScaler> scaler;
        ComPtr<IWICFormatConverter> conv;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
        if (SUCCEEDED(hr)) hr = f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec);
        if (SUCCEEDED(hr)) hr = dec->GetFrame(0, &frame);
        if (SUCCEEDED(hr)) hr = f->CreateBitmapScaler(&scaler);
        if (SUCCEEDED(hr)) hr = scaler->Initialize(frame.Get(), 8, 8, WICBitmapInterpolationModeFant);
        if (SUCCEEDED(hr)) hr = f->CreateFormatConverter(&conv);
        if (SUCCEEDED(hr))
            hr = conv->Initialize(scaler.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                  WICBitmapPaletteTypeCustom);
        BYTE px[8 * 8 * 4];
        if (SUCCEEDED(hr)) hr = conv->CopyPixels(nullptr, 8 * 4, sizeof(px), px);
        if (SUCCEEDED(hr)) {
            unsigned sum[3] = {0, 0, 0};
            for (int i = 0; i < 64; ++i)
                for (int k = 0; k < 3; ++k) sum[k] += px[i * 4 + k];
            out = ((sum[0] / 64) << 24) | ((sum[1] / 64) << 16) | ((sum[2] / 64) << 8) | 0xFFu;
        }
    }
    if (com) CoUninitialize();
    return out;
}

std::thread g_tintThread;   // joined before the next one and at unload (never left running past the mod)

void SetArt(const media::Track& t) {
    if (t.artPath == g_artPath) return;
    g_artPath = t.artPath;
    g_art.cover = g_artPath.empty() ? sv::Texture{} : g_ui.LoadTexture(Narrow(g_artPath));
    // Off the draw path: a worker reads the colour; a newer track's result replaces an older one.
    const std::uint32_t gen = ++g_tintGen;
    g_tintResult = 0;
    if (g_artPath.empty()) return;
    if (g_tintThread.joinable()) g_tintThread.join();   // a 64-pixel decode: milliseconds
    g_tintThread = std::thread([gen, path = g_artPath] {
        const std::uint32_t c = AverageColor(path);
        if (g_tintGen == gen) g_tintResult = c;
    });
}

// The material's tint eases toward the cover's colour (or back to neutral).
void UpdateTint(float dt) {
    const std::uint32_t target = g_tintResult.load();
    if (!target) {
        g_art.tint = 0;
        g_tintStarted = false;
        return;
    }
    const float k = std::min(1.0f, dt / 250.0f);
    for (int i = 0; i < 3; ++i) {
        const float v = static_cast<float>((target >> (24 - 8 * i)) & 0xFF);
        g_tintMix[i] = g_tintStarted ? g_tintMix[i] + (v - g_tintMix[i]) * k : v;
    }
    g_tintStarted = true;
    g_art.tint = (static_cast<std::uint32_t>(g_tintMix[0]) << 24) | (static_cast<std::uint32_t>(g_tintMix[1]) << 16) |
                 (static_cast<std::uint32_t>(g_tintMix[2]) << 8) | 0xFFu;
}

// Toast presence over its life: eases in, holds, eases out.
float ToastPresence(float ms) {
    if (ms < kToastIn) return sv::anim::EaseOutCubic(ms / kToastIn);
    if (ms > kToastMs - kToastOut) return 1 - sv::anim::EaseInCubic((ms - (kToastMs - kToastOut)) / kToastOut);
    return 1;
}

}  // namespace

void Shutdown() {
    if (g_tintThread.joinable()) g_tintThread.join();
    g_ui.Shutdown();   // joins the text renderer's worker
}

void Init(const std::wstring& dataDir, const Keys& keys) {
    g_keys = keys;
    const std::wstring dir = dataDir + L"\\ui";
    CreateDirectoryW(dir.c_str(), nullptr);
    const int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    if (sw > 0 && sh > 0) g_ui.SetScreen(static_cast<float>(sw), static_cast<float>(sh));
    g_ui.Init(std::filesystem::path(dir) / L"shadcn-vi");
    g_text.SetCacheDir(std::filesystem::path(dir) / L"shadcn-vi" / L"text");
    g_ui.SetTextFallback(&g_text);
    g_art.tile = Load(L"SPOTIFY_TILE", dir);
}

void NowPlaying(const media::Track& t) {
    if (t.title.empty()) return;
    g_toast = t;
    g_toastAt = Clock::now();
}

void Pressed(Control c) {
    const int i = static_cast<int>(c);
    if (i >= 0 && i < kControlCount) g_pressedAt[i] = Clock::now();
    g_hintsDone = true;
}

void Draw(const Frame& f) {
    const float dt = g_clock.Tick();
    const auto now = Clock::now();
    if (f.track) SetArt(*f.track);
    UpdateTint(dt);

    const bool panelWanted = f.menuOpen && f.selected && f.track && f.track->present;
    if (panelWanted && !g_panelWanted) g_hintsFrom = now;   // the panel opens: show the key hints for a while
    g_panelWanted = panelWanted;
    g_panel = sv::anim::Approach(g_panel, panelWanted ? 1.0f : 0.0f, dt, 200.0f);
    g_tileSel = sv::anim::Approach(g_tileSel, f.selected ? 1.0f : 0.0f, dt, 150.0f);

    const float sinceOpen = std::chrono::duration<float, std::milli>(now - g_hintsFrom).count();
    const bool hintsWanted = panelWanted && !g_hintsDone && sinceOpen > 350 && sinceOpen < kHintsMs;
    g_hints = sv::anim::Approach(g_hints, hintsWanted ? 1.0f : 0.0f, dt, hintsWanted ? 300.0f : 400.0f);
    g_motion.hints = sv::anim::Smoothstep(g_hints);
    g_motion.artScale = g_artScale.Update(f.track && !f.track->playing ? 0.92f : 1.0f, dt, 110.0f);
    for (int i = 0; i < kControlCount; ++i) {
        const float ms = std::chrono::duration<float, std::milli>(now - g_pressedAt[i]).count();
        g_motion.pulse[i] = g_pressedAt[i] != Clock::time_point{} && ms < kPulseMs
                                ? std::sin(3.14159265f * ms / kPulseMs) : 0.0f;   // down and back up: a tap
    }

    // With the real station on the wheel the game draws the tile and the name lines itself; without it (another
    // game build) we draw stand-ins beside the list.
    if (f.menuOpen && !f.realStation) layout::Tile(g_ui, g_art, g_tileSel);
    if (g_panel > 0 && f.track) {
        const float a = sv::anim::Smoothstep(g_panel);
        if (!f.realStation) {
            sv::ScopedOpacity fade(g_ui, a);
            layout::Name(g_ui, f);
        }
        layout::Panel(g_ui, f, g_keys, a, GetTickCount64(), g_art, g_motion);
    }
    // The toast: only outside the radio list (the panel says it there).
    if (g_toastAt != Clock::time_point{} && !f.menuOpen) {
        const float ms = std::chrono::duration<float, std::milli>(now - g_toastAt).count();
        if (ms < kToastMs) layout::Toast(g_ui, g_toast, ToastPresence(ms), g_art);
        else g_toastAt = {};
    }
}

}  // namespace sr::ui

#endif  // SR_UI_LAYOUT_ONLY
