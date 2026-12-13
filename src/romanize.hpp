// Latin letters for text the game's own font can't draw (the radio wheel's song lines): Japanese to Hepburn romaji
// (kanji through Windows' Japanese phonetic analyzer; kanji-only text, which may be Chinese, gets its Japanese
// reading too), Korean to Revised Romanization, Russian/Ukrainian/Greek letters to Latin, fullwidth forms to
// ASCII; every other script through Windows' ICU transliterator (Arabic, Hebrew, Thai, Indic, Armenian, Georgian,
// accented Latin...). What none of them can do (Lao, Khmer, emoji) is dropped.
#pragma once
#include <string>

namespace sr::romanize {

// Never blocks: the kanji readings come from a worker thread. Until one is ready, the result uses the kana/hangul/
// letter tables alone (kanji left out); call again later (each frame is fine, it is cached) for the full one.
// context: the rest of the track (title + artist + album): any kana in it makes kanji Japanese, else Chinese.
std::string Latin(const std::string& utf8, const std::string& context = {});

// True when every code point is one the game's font draws (ASCII and Latin-1).
bool Drawable(const std::string& utf8);

void Stop();   // joins the worker

}  // namespace sr::romanize
