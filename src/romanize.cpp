#include "romanize.hpp"

#include <windows.h>

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>

#include <cstdlib>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

namespace sr::romanize {
namespace {

// ---- UTF-8 <-> code points ----------------------------------------------------------------------------------
std::u32string Decode(const std::string& s) {
    std::u32string o;
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        char32_t cp = 0;
        int n = 0;
        if (c < 0x80) cp = c, n = 1;
        else if ((c & 0xE0) == 0xC0) cp = c & 0x1F, n = 2;
        else if ((c & 0xF0) == 0xE0) cp = c & 0x0F, n = 3;
        else if ((c & 0xF8) == 0xF0) cp = c & 0x07, n = 4;
        else { ++i; continue; }
        if (i + n > s.size()) break;
        bool ok = true;
        for (int k = 1; k < n; ++k) {
            const unsigned char d = static_cast<unsigned char>(s[i + k]);
            if ((d & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (d & 0x3F);
        }
        i += ok ? n : 1;
        if (ok) o.push_back(cp);
    }
    return o;
}

void Put(std::string& o, char32_t cp) {
    if (cp < 0x80) o.push_back(static_cast<char>(cp));
    else if (cp < 0x800) {
        o.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        o.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        o.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        o.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::wstring Wide(const std::u32string& s) {
    std::wstring o;
    for (char32_t cp : s) {
        if (cp >= 0x10000) {
            cp -= 0x10000;
            o.push_back(static_cast<wchar_t>(0xD800 + (cp >> 10)));
            o.push_back(static_cast<wchar_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            o.push_back(static_cast<wchar_t>(cp));
        }
    }
    return o;
}

std::u32string FromWide(const wchar_t* s, std::size_t n) {
    std::u32string o;
    for (std::size_t i = 0; i < n; ++i) {
        char32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00);
        o.push_back(c);
    }
    return o;
}

bool IsKana(char32_t c) { return (c >= 0x3041 && c <= 0x3096) || (c >= 0x30A1 && c <= 0x30FA) || c == 0x30FC; }
bool IsHan(char32_t c) {
    return (c >= 0x3400 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0x20000 && c <= 0x3134F) ||
           c == 0x3005;   // 々
}
bool IsHangul(char32_t c) { return c >= 0xAC00 && c <= 0xD7A3; }
bool FontHas(char32_t c) { return c >= 0x20 && c < 0x100 && !(c >= 0x7F && c < 0xA0); }   // Latin-1: what the game's fonts carry

// ---- kana (Hepburn) -----------------------------------------------------------------------------------------
// U+3041..U+3096, katakana is the same + 0x60. "" for the small tsu (doubles the next consonant).
const char* const kKana[86] = {
    "a",  "a",  "i",  "i",  "u",  "u",  "e",  "e",  "o",  "o",                                       // 3041
    "ka", "ga", "ki", "gi", "ku", "gu", "ke", "ge", "ko", "go",                                       // 304B
    "sa", "za", "shi", "ji", "su", "zu", "se", "ze", "so", "zo",                                      // 3055
    "ta", "da", "chi", "ji", "",  "tsu", "zu", "te", "de", "to", "do",                                // 305F
    "na", "ni", "nu", "ne", "no",                                                                     // 306A
    "ha", "ba", "pa", "hi", "bi", "pi", "fu", "bu", "pu", "he", "be", "pe", "ho", "bo", "po",          // 306F
    "ma", "mi", "mu", "me", "mo",                                                                     // 307E
    "ya", "ya", "yu", "yu", "yo", "yo",                                                               // 3083
    "ra", "ri", "ru", "re", "ro",                                                                     // 3089
    "wa", "wa", "i",  "e",  "o",  "n",  "vu", "ka", "ke"};                                            // 308E

char32_t ToHira(char32_t c) { return (c >= 0x30A1 && c <= 0x30F6) ? c - 0x60 : c; }
bool SmallY(char32_t h) { return h == 0x3083 || h == 0x3085 || h == 0x3087; }
bool SmallV(char32_t h) { return h == 0x3041 || h == 0x3043 || h == 0x3045 || h == 0x3047 || h == 0x3049; }

// ---- hangul (Revised Romanization) --------------------------------------------------------------------------
const char* const kInitial[19] = {"g", "kk", "n", "d", "tt", "r", "m", "b", "pp", "s",
                                  "ss", "", "j", "jj", "ch", "k", "t", "p", "h"};
const char* const kVowel[21] = {"a", "ae", "ya", "yae", "eo", "e", "yeo", "ye", "o", "wa", "wae",
                                "oe", "yo", "u", "wo", "we", "wi", "yu", "eu", "ui", "i"};
const char* const kFinal[28] = {"",  "k", "k", "k", "n", "n", "n", "t", "l", "k", "m", "l", "l", "l",
                                "p", "l", "m", "p", "p", "t", "t", "ng", "t", "t", "k", "t", "p", "t"};

// ---- Cyrillic and Greek -------------------------------------------------------------------------------------
const char* const kCyr[64] = {  // U+0410..U+044F: А..я
    "A", "B", "V", "G", "D", "E", "Zh", "Z", "I", "Y", "K", "L", "M", "N", "O", "P",
    "R", "S", "T", "U", "F", "Kh", "Ts", "Ch", "Sh", "Shch", "", "Y", "", "E", "Yu", "Ya",
    "a", "b", "v", "g", "d", "e", "zh", "z", "i", "y", "k", "l", "m", "n", "o", "p",
    "r", "s", "t", "u", "f", "kh", "ts", "ch", "sh", "shch", "", "y", "", "e", "yu", "ya"};
const char* CyrExtra(char32_t c) {
    switch (c) {
        case 0x401: return "Yo";  case 0x451: return "yo";
        case 0x404: return "Ye";  case 0x454: return "ye";
        case 0x406: return "I";   case 0x456: return "i";
        case 0x407: return "Yi";  case 0x457: return "yi";
        case 0x490: return "G";   case 0x491: return "g";
        case 0x40E: return "U";   case 0x45E: return "u";
        default: return nullptr;
    }
}
const char* const kGreek[25] = {  // U+03B1..U+03C9: α..ω (ς at 03C2)
    "a", "v", "g", "d", "e", "z", "i", "th", "i", "k", "l", "m", "n", "x", "o", "p", "r", "s", "s", "t", "y",
    "f", "ch", "ps", "o"};
const char* GreekAccented(char32_t c) {
    switch (c) {
        case 0x3AC: return "a"; case 0x3AD: return "e"; case 0x3AE: return "i"; case 0x3AF: return "i";
        case 0x3CC: return "o"; case 0x3CD: return "y"; case 0x3CE: return "o"; case 0x3CA: return "i";
        case 0x3CB: return "y"; case 0x390: return "i"; case 0x3B0: return "y";
        default: return nullptr;
    }
}

// ---- every other script: Windows' ICU (icu.dll, Windows 10 1903+), "Any-Latin; Latin-ASCII" -----------------
// Arabic, Persian, Hebrew, Thai, Devanagari, Bengali, Gurmukhi, Tamil, Telugu, Serbian/Macedonian Cyrillic,
// Armenian, Georgian, Burmese, Ethiopic, Polish/Vietnamese/Turkish accents... Loaded at run time: without it, those
// are left out. What it can't do (Lao, Khmer, emoji) is left out too.
using UTrans = void;
using OpenU = UTrans*(__cdecl*)(const char16_t*, int32_t, int, const char16_t*, int32_t, void*, int*);
using TransUChars = void(__cdecl*)(const UTrans*, char16_t*, int32_t*, int32_t, int32_t, int32_t*, int*);
using CloseT = void(__cdecl*)(UTrans*);
std::mutex g_icuMu;
UTrans* g_icu = nullptr;
TransUChars g_trans = nullptr;
CloseT g_icuClose = nullptr;
bool g_icuTried = false;

std::string Icu(const std::string& in) {
    bool need = false;
    for (char32_t c : Decode(in)) need |= !FontHas(c);
    if (!need) return in;
    std::lock_guard<std::mutex> lock(g_icuMu);
    if (!g_icuTried) {
        g_icuTried = true;
        if (HMODULE m = LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
            auto open = reinterpret_cast<OpenU>(GetProcAddress(m, "utrans_openU"));
            g_trans = reinterpret_cast<TransUChars>(GetProcAddress(m, "utrans_transUChars"));
            g_icuClose = reinterpret_cast<CloseT>(GetProcAddress(m, "utrans_close"));
            int err = 0;
            if (open && g_trans && g_icuClose) g_icu = open(u"Any-Latin; Latin-ASCII", -1, 0, nullptr, 0, nullptr, &err);
            if (err > 0) g_icu = nullptr;
        }
    }
    std::string out;
    if (g_icu) {
        const std::wstring w = Wide(Decode(in));
        std::u16string buf(w.begin(), w.end());
        const int32_t cap = static_cast<int32_t>(buf.size() * 4 + 16);
        buf.resize(static_cast<std::size_t>(cap));
        int32_t len = static_cast<int32_t>(w.size()), limit = len;
        int err = 0;
        g_trans(g_icu, buf.data(), &len, cap, 0, &limit, &err);
        if (err <= 0 && len >= 0 && len <= cap) {
            const std::u32string r = FromWide(reinterpret_cast<const wchar_t*>(buf.data()), static_cast<std::size_t>(len));
            for (char32_t c : r)
                if (FontHas(c)) Put(out, c);
            return out;
        }
    }
    for (char32_t c : Decode(in))
        if (FontHas(c)) Put(out, c);
    return out;
}

// Every code point the game's font lacks, by the tables; what has no table (and kanji, until read) is dropped.
std::string Tables(const std::u32string& s) {
    std::string o;
    bool doubleNext = false;
    auto appendSyl = [&](std::string syl) {
        if (doubleNext && !syl.empty()) {
            o += syl.compare(0, 2, "ch") == 0 ? 't' : syl[0];
            doubleNext = false;
        }
        o += syl;
    };
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char32_t c = s[i];
        if (FontHas(c)) {
            doubleNext = false;
            Put(o, c);
            continue;
        }
        if (IsKana(c)) {
            if (c == 0x30FC) {   // ー: the vowel again
                for (auto it = o.rbegin(); it != o.rend(); ++it)
                    if (std::string("aeiou").find(*it) != std::string::npos) { o.push_back(*it); break; }
                continue;
            }
            const char32_t h = ToHira(c);
            if (h < 0x3041 || h > 0x3096) {   // ヷ..ヺ
                appendSyl(c == 0x30F7 ? "va" : c == 0x30F8 ? "vi" : c == 0x30F9 ? "ve" : "vo");
                continue;
            }
            if (h == 0x3063) { doubleNext = true; continue; }
            std::string syl = kKana[h - 0x3041];
            const char32_t n = i + 1 < s.size() ? ToHira(s[i + 1]) : 0;
            if (syl.size() >= 2 && syl.back() == 'i' && SmallY(n) && h != 0x3043 && h != 0x3044) {
                const char* y = kKana[n - 0x3041];   // ya / yu / yo
                syl.pop_back();
                if (syl == "sh" || syl == "ch" || syl == "j") syl += y + 1;
                else syl += y;
                ++i;
            } else if (syl.size() >= 2 && SmallV(n)) {   // ファ fa, ティ ti, ウィ wi...
                syl.pop_back();
                if (syl == "ts" || syl == "f" || syl == "v" || syl == "t" || syl == "d" || syl == "w" || syl == "sh" ||
                    syl == "ch" || syl == "j") {
                    syl += kKana[n - 0x3041];
                    ++i;
                } else {
                    syl = kKana[h - 0x3041];
                }
            }
            appendSyl(syl);
            continue;
        }
        doubleNext = false;
        if (IsHangul(c)) {
            const unsigned v = static_cast<unsigned>(c - 0xAC00);
            o += kInitial[v / 588];
            o += kVowel[(v % 588) / 28];
            o += kFinal[v % 28];
            // syllables of a word run together; the font's own spaces stay
            continue;
        }
        if (c >= 0x410 && c <= 0x44F) { o += kCyr[c - 0x410]; continue; }
        if (const char* x = CyrExtra(c)) { o += x; continue; }
        if (c >= 0x391 && c <= 0x3A9) {   // capitals: as the small ones, first letter up
            std::string g = kGreek[c - 0x391 + (c > 0x3A1 ? 0 : 0)];
            if (!g.empty()) g[0] = static_cast<char>(g[0] - 32);
            o += g;
            continue;
        }
        if (c >= 0x3B1 && c <= 0x3C9) { o += kGreek[c - 0x3B1]; continue; }
        if (const char* x = GreekAccented(c)) { o += x; continue; }
        if (c >= 0xFF01 && c <= 0xFF5E) { Put(o, c - 0xFEE0); continue; }   // fullwidth ASCII
        switch (c) {
            case 0x3000: case 0x30FB: case 0x2009: case 0x200A: case 0x2002: case 0x2003: o.push_back(' '); continue;
            case 0x3001: case 0xFF64: o += ", "; continue;
            case 0x3002: case 0xFF61: o += ". "; continue;
            case 0x300C: case 0x300D: case 0x300E: case 0x300F: case 0x201C: case 0x201D: o.push_back('"'); continue;
            case 0x2018: case 0x2019: o.push_back('\''); continue;
            case 0x2013: case 0x2014: case 0x2015: case 0x301C: case 0xFF5E: o += " - "; continue;
            case 0x3010: case 0x3014: case 0xFF08: o.push_back('('); continue;
            case 0x3011: case 0x3015: case 0xFF09: o.push_back(')'); continue;
            case 0x2026: o += "..."; continue;
            case 0x2665: case 0x2661: case 0x2606: case 0x2605: case 0x266A: case 0x266B: o.push_back(' '); continue;
            default: break;
        }
        Put(o, c);   // the rest: Windows' transliterator below
    }
    o = Icu(o);
    // collapse spaces
    std::string t;
    for (char ch : o) {
        if (ch == ' ' && (t.empty() || t.back() == ' ')) continue;
        t.push_back(ch);
    }
    while (!t.empty() && t.back() == ' ') t.pop_back();
    return t;
}

// ---- the kanji dictionary (assets/kanji.txt from Unihan, a resource of the plugin) -----------------------------
struct Kanji {
    std::u32string on;
    std::vector<std::u32string> kun;
    std::string pinyin;
};
std::once_flag g_dictOnce;
std::unordered_map<char32_t, Kanji> g_dict;

void LoadDict() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&LoadDict), &self);
    HRSRC r = FindResourceW(self, L"KANJI_READINGS", MAKEINTRESOURCEW(10));   // RT_RCDATA
    HGLOBAL h = r ? LoadResource(self, r) : nullptr;
    const char* p = h ? static_cast<const char*>(LockResource(h)) : nullptr;
    if (!p) return;
    const std::string text(p, SizeofResource(self, r));
    g_dict.reserve(28000);
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        std::string f[4];
        std::size_t a = 0;
        for (int k = 0; k < 4; ++k) {
            const std::size_t b = k < 3 ? line.find('\t', a) : line.size();
            if (b == std::string::npos) break;
            f[k] = line.substr(a, b - a);
            a = b + 1;
        }
        const char32_t cp = static_cast<char32_t>(std::strtoul(f[0].c_str(), nullptr, 16));
        if (!cp) continue;
        Kanji e;
        e.on = Decode(f[1]);
        for (std::size_t s = 0; s < f[2].size();) {
            std::size_t t = f[2].find(' ', s);
            if (t == std::string::npos) t = f[2].size();
            if (t > s) e.kun.push_back(Decode(f[2].substr(s, t - s)));
            s = t + 1;
        }
        e.pinyin = f[3];
        g_dict.emplace(cp, std::move(e));
    }
}

const Kanji* Lookup(char32_t c) {
    std::call_once(g_dictOnce, LoadDict);
    auto it = g_dict.find(c);
    return it == g_dict.end() ? nullptr : &it->second;
}

bool IsHira(char32_t c) { return c >= 0x3041 && c <= 0x3096; }

// Japanese: kanji to kana by the dictionary. A lone kanji with okurigana after it takes the kun reading whose ending
// matches them (駆ける: かける - ける = か); a lone one without, its first kun; runs of two or more, on readings
// (孤独: こどく), with the small tsu where the sound doubles (結束: けっそく). 々 repeats the one before.
std::u32string DictJapanese(const std::u32string& s) {
    std::u32string out;
    for (std::size_t i = 0; i < s.size();) {
        if (!IsHan(s[i])) {
            out.push_back(s[i++]);
            continue;
        }
        std::size_t j = i;
        while (j < s.size() && IsHan(s[j])) ++j;
        std::vector<std::u32string> parts;
        for (std::size_t k = i; k < j; ++k) {
            if (s[k] == 0x3005) {   // 々
                parts.push_back(parts.empty() ? std::u32string() : parts.back());
                continue;
            }
            const Kanji* e = Lookup(s[k]);
            if (!e) {
                parts.emplace_back();
                continue;
            }
            if (j - i == 1) {
                std::u32string okuri;
                for (std::size_t m = j; m < s.size() && m < j + 4 && IsHira(s[m]); ++m) okuri.push_back(s[m]);
                std::u32string best;
                std::size_t score = 0;
                for (const auto& kun : e->kun) {
                    for (std::size_t n = (std::min)(kun.size() > 0 ? kun.size() - 1 : 0, okuri.size()); n > score; --n) {
                        if (kun.compare(kun.size() - n, n, okuri, 0, n) == 0) {
                            best = kun.substr(0, kun.size() - n);
                            score = n;
                            break;
                        }
                    }
                }
                if (score == 0) best = !e->kun.empty() ? e->kun.front() : e->on;
                parts.push_back(best);
            } else {
                parts.push_back(!e->on.empty() ? e->on : !e->kun.empty() ? e->kun.front() : std::u32string());
            }
        }
        for (std::size_t k = 0; k < parts.size(); ++k) {
            std::u32string p = parts[k];
            if (k + 1 < parts.size() && !p.empty() && !parts[k + 1].empty()) {
                const char32_t last = p.back(), next = parts[k + 1].front();
                const bool kRow = next >= 0x304B && next <= 0x3054, sRow = next >= 0x3055 && next <= 0x305E,
                           tRow = next >= 0x305F && next <= 0x3069;
                if (((last == 0x3064 || last == 0x3061) && (kRow || sRow || tRow)) ||
                    ((last == 0x304F || last == 0x304D) && kRow))
                    p.back() = 0x3063;   // っ
            }
            out += p;
        }
        if (j < s.size() && !IsKana(s[j]) && s[j] != U' ') out.push_back(U' ');
        i = j;
    }
    return out;
}

// Word breaks where the script changes (no spaces in Japanese): katakana <-> anything, kana -> kanji, and after a
// kanji compound. A lone kanji keeps its okurigana and particle (駆ける, 月が).
std::u32string Segment(const std::u32string& s) {
    auto cls = [](char32_t c) { return IsHan(c) ? 1 : (c >= 0x3041 && c <= 0x309F) ? 2 : IsKana(c) ? 3 : 0; };
    std::u32string out;
    std::size_t hanRun = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const int now = cls(s[i]), before = i ? cls(s[i - 1]) : 0;
        if (i && now && before && now != before && out.back() != U' ') {
            const bool okuri = before == 1 && now == 2 && hanRun == 1;
            if (!okuri) out.push_back(U' ');
        }
        hanRun = now == 1 ? hanRun + 1 : 0;
        out.push_back(s[i]);
    }
    return out;
}

// Chinese: pinyin, a syllable per character, spaced.
std::u32string DictChinese(const std::u32string& s) {
    std::u32string out;
    for (char32_t c : s) {
        if (!IsHan(c)) {
            out.push_back(c);
            continue;
        }
        const Kanji* e = Lookup(c);
        if (!e || e->pinyin.empty()) continue;
        if (!out.empty() && out.back() != U' ') out.push_back(U' ');
        for (char ch : e->pinyin) out.push_back(static_cast<unsigned char>(ch));
        out.push_back(U' ');
    }
    return out;
}

// ---- kanji readings (worker) -----------------------------------------------------------------------------------
std::mutex g_mu;
std::condition_variable g_cv;
std::deque<std::string> g_queue;
std::set<std::string> g_queued;
std::unordered_map<std::string, std::string> g_done;
std::thread g_worker;
bool g_quit = false;

// Japanese: the reading (yomi, hiragana) from Windows' Japanese phonetic analyzer, phrase by phrase.
// (The older IFELanguage / MSIME.Japan returns nothing on current Windows.) Kanji-only titles, which may be
// Chinese, get the Japanese reading too: better than nothing on the wheel.
std::u32string JapaneseReading(const std::u32string& s) {
    using namespace winrt::Windows::Globalization;
    const std::wstring w = Wide(s);
    std::u32string out;
    // The analyzer takes at most 100 characters per call.
    for (std::size_t at = 0; at < w.size(); at += 100) {
        const std::wstring part = w.substr(at, 100);
        auto words = JapanesePhoneticAnalyzer::GetWords(winrt::hstring(part), false);
        for (const auto& ph : words) {
            const winrt::hstring y = ph.YomiText();
            const winrt::hstring d = ph.DisplayText();
            if (ph.IsPhraseStart() && !out.empty() && out.back() != U' ') out.push_back(U' ');
            out += FromWide(y.empty() ? d.c_str() : y.c_str(), y.empty() ? d.size() : y.size());
        }
    }
    return out;
}

void Worker() {
    try {
        winrt::init_apartment(winrt::apartment_type::single_threaded);   // the analyzer is STA-only
    } catch (...) {
    }
    for (;;) {
        std::string job;
        {
            std::unique_lock<std::mutex> lock(g_mu);
            g_cv.wait(lock, [] { return g_quit || !g_queue.empty(); });
            if (g_quit) break;
            job = std::move(g_queue.front());
            g_queue.pop_front();
        }
        // job: "J" + the text. Windows' analyzer reads whole words (needs Japanese language data on the PC);
        // without it, the dictionary's reading stays.
        const std::u32string s = Decode(job.substr(1));
        std::u32string reading;
        try {
            reading = JapaneseReading(s);
        } catch (...) {
            reading.clear();
        }
        std::string result = Tables(reading.empty() ? DictJapanese(Segment(s)) : reading);
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_done.size() > 512) g_done.clear();
        g_done[job] = std::move(result);
        g_queued.erase(job);
    }
    winrt::uninit_apartment();
}

}  // namespace

bool Drawable(const std::string& utf8) {
    for (char32_t c : Decode(utf8))
        if (!FontHas(c)) return false;
    return true;
}

std::string Latin(const std::string& utf8, const std::string& context) {
    if (Drawable(utf8)) return utf8;
    const std::u32string s = Decode(utf8);
    bool han = false, kana = false;
    for (char32_t c : s) han |= IsHan(c), kana |= IsKana(c);
    if (!han) return Tables(kana ? Segment(s) : s);   // the tables do it all
    if (!kana)
        for (char32_t c : Decode(context)) kana |= IsKana(c);
    if (!kana) return Tables(DictChinese(s));
    const std::string key = "J" + utf8;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (auto it = g_done.find(key); it != g_done.end()) return it->second;
        if (!g_quit) {
            if (!g_worker.joinable()) g_worker = std::thread(Worker);
            if (g_queued.insert(key).second) {
                g_queue.push_back(key);
                g_cv.notify_one();
            }
        }
    }
    return Tables(DictJapanese(Segment(s)));   // the dictionary now; Windows' word reading once (and if) it is ready
}

void Stop() {
    {
        std::lock_guard<std::mutex> lock(g_icuMu);
        if (g_icu && g_icuClose) g_icuClose(g_icu);
        g_icu = nullptr;
        g_icuTried = true;
    }
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_quit = true;
    }
    g_cv.notify_all();
    if (g_worker.joinable()) g_worker.join();
}

}  // namespace sr::romanize
