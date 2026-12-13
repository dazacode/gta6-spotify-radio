// Reads which of the game's HUD components show, the way VODKA's mouselook does (crates/larp-hle/src/mouselook.rs):
// the HUD manager's sorted table of (name hash, component). The addresses hold for one game image only, so
// everything here checks the image's build id first and answers "unknown" for any other.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace sr::hud {

// The quick select (weapon / equipment / radio wheel) component.
inline constexpr std::uint32_t kQuickSelect = 0x2c790e9c;

// Finds the game image. False when it is not the build these addresses are for.
bool Init();
bool Known();
// -1 unknown, 0 hidden, 1 shown.
int Visible(std::uint32_t hash);
// True while a pause, map or frontend screen is up (the radio menu cannot be).
bool Paused();
// Name hashes of every component that shows now (sorted), for finding the radio's.
std::vector<std::uint32_t> VisibleList();
std::string Describe();

}  // namespace sr::hud
