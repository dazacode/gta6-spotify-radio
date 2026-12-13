# Spotify Radio for GTA 6

By [dazacode](https://github.com/dazacode)

[![CI](https://github.com/dazacode/gta6-spotify-radio/actions/workflows/ci.yml/badge.svg)](https://github.com/dazacode/gta6-spotify-radio/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/dazacode/gta6-spotify-radio)](https://github.com/dazacode/gta6-spotify-radio/releases/latest)
[![Licence: GPL-3.0-or-later](https://img.shields.io/badge/licence-GPL--3.0--or--later-blue)](LICENSE)

A GTA VI mod that puts Spotify on the in-game radio wheel as a real station. Pick **Spotify** on the wheel and the
Spotify app on your PC plays through the car's radio, with the album cover as the station tile and the song in the
game's own wheel text. It is a ScriptHook VI plugin, installed with Keystone.

No Spotify login or API key: the mod controls the Spotify desktop app through Windows' media controls, and nothing
leaves your PC.

![The Spotify station on GTA VI's radio wheel, with the album cover as its tile](docs/images/ingame-wheel.png)

*Spotify on GTA VI's radio wheel (in-game screenshot).*

![The Now Playing panel: cover, title, artist, scrubber, playback controls, volume and key hints](docs/images/player.png)

*The Now Playing panel and a song toast. This is an offline render of the mod's own drawing code
(`src/player_ui.cpp`) over a plain backdrop, not a game screenshot.*

**[Download the latest release](https://github.com/dazacode/gta6-spotify-radio/releases/latest)** ·
[Website](https://dazacode.github.io/gta6-spotify-radio/) · [Install](#install) · [Keys](#keys) ·
[Troubleshooting](#troubleshooting-and-faq)

## Features

- **A real station.** "Spotify" sits on the radio wheel next to the game's stations. Its tile is the current
  song's album cover, and the wheel shows the title and artist in the game's font.
- **Sounds like the game's radio.** The music goes through the game's own audio mixer, so it gets the car speakers,
  the fade with distance when you step out, and the game's radio volume setting.
- **Keeps playing in menus.** When the game pauses (pause menu, map) or hitches, the mod crossfades to its own
  output and back, so the song does not cut out.
- **Now Playing panel.** Under the radio wheel: cover, title, artist, album, a scrubber with the time left,
  shuffle, previous, play/pause, next, repeat, volume, and key hints that fade out after a while. A toast in the top
  right corner shows each new song. Drawn with [shadcn-vi](https://github.com/dazacode/shadcn-vi).
- **Any language.** The panel draws Japanese, Korean, Chinese, Cyrillic, Arabic and other scripts. The game's wheel
  font only has Latin letters, so the wheel gets a romanized title (Japanese and Chinese from a kanji reading table,
  other scripts through Windows' transliteration).
- **Keyboard controls.** Skip, pause, shuffle, repeat and volume from the game, rebindable.
- **No account.** Works with the Spotify desktop app as it is: no login, no API key, no network calls by the mod.

## Compatibility

The station engine patches the game's radio code, so it is tied to one game build:

| | |
|---|---|
| Game | GTA VI, Xbox build **1.0.2.1** |
| PC runtime | **VODKA**, game image `b99f876b74d4a77f` |
| Mod loader | Keystone, with ScriptHook VI 0.4 or newer |

On any other build the station engine checks the game code, finds it does not match, patches nothing and says so
in the log. The mod then runs its **fallback mode**: tune the car radio to **Off** and the Off slot plays Spotify,
with a car-speaker effect that fades as you walk away from the car. The panel, toasts and keys work in both modes.

ScriptHook VI runs plugins in story mode only.

## Requirements

- Windows 10 version 1903 or newer, or Windows 11.
- The **Spotify desktop app** on the same PC, playing on this computer (not on another device through Spotify
  Connect). The app from spotify.com and the Microsoft Store version both work.
- GTA VI on the build above, started through [Keystone](https://github.com/dazacode/keystone).
- [ScriptHook VI](https://github.com/modpapi/scripthook-vi) 0.4 or newer, installed as the Keystone mod
  `modpapi.scripthook-vi`.

## Install

### With Keystone (recommended)

1. Download `spotify-radio-v1.0.0.zip` from the
   [latest release](https://github.com/dazacode/gta6-spotify-radio/releases/latest).
2. Unzip it into your game's `mods` folder. You should end up with:
   ```
   <game>\mods\dazacode.spotify-radio\mod.json
   <game>\mods\dazacode.spotify-radio\spotify_radio.asi
   ```
3. Open Spotify and start playing something.
4. Run `keystone play` (or press **p** in the `keystone` TUI). `keystone list` should show
   `dazacode.spotify-radio` as `ok`.

Keystone hands the plugin to ScriptHook VI, so the mod's files end up in ScriptHook VI's folder:

```
<game>\mods\modpapi.scripthook-vi\shvi\spotify-radio\spotify_radio.ini   settings
<game>\mods\modpapi.scripthook-vi\shvi\shvi.log                          log
```

### Manual install (without Keystone)

Copy `spotify_radio.asi` into ScriptHook VI's `shvi\plugins\` folder (for a game-folder install of ScriptHook VI:
`<game>\shvi\plugins\spotify_radio.asi`) and start the game. Settings and the log are then in that `shvi` folder:
`shvi\spotify-radio\spotify_radio.ini` and `shvi\shvi.log`.

### Uninstall

Delete the `dazacode.spotify-radio` folder (or `spotify_radio.asi`). To remove the settings as well, delete
`shvi\spotify-radio\`. The mod lowers Spotify's own volume while it plays it and puts it back when it stops; if the
game crashed, it puts it back on the next start. You can also reset it in Windows' volume mixer.

## Usage

1. Play something in Spotify.
2. Get in a car with a radio and open the radio wheel.
3. Pick the station called **Spotify**. The music comes through the car, and the panel appears under the wheel.

Picking another station fades Spotify out and pauses it a few seconds later. Coming back to the Spotify station
resumes it.

### Keys

These work while the Spotify station is playing. The volume keys also work while the radio wheel is open.

| Key | Action |
|---|---|
| `]` | Next song |
| `[` | Previous song |
| `'` | Play / pause |
| `;` | Shuffle on / off |
| `/` | Repeat: off, playlist, song |
| `-` | Station volume down |
| `=` | Station volume up |
| `\` | Show the song toast again |

Rebind them in the `[keys]` section of `spotify_radio.ini`. The volume keys change the level for this session; set
`volume` in the ini to keep a level.

## Settings

`spotify_radio.ini` is written with the defaults the first time the game starts with the mod. Changes apply the next
time the game starts.

| Section | Key | Default | Meaning |
|---|---|---|---|
| `[station]` | `name` | *(empty)* | Station name. Empty: "Spotify". |
| | `app` | `spotify` | Which media app to follow: part of its Windows app id. `*` follows whatever is playing. |
| | `game_station` | `1` | `1`: the real station on the wheel (build 1.0.2.1). `0`: always use the Off-slot fallback. |
| | `album_art` | `1` | The station tile shows the song's cover. `0`: the Spotify icon. |
| | `pause_when_off` | `1` | Pause Spotify when you switch to another station or leave the car. `0` lets it play on, muted. |
| | `show_card` | `1` | Show the song toast when you tune in and on each new song. |
| | `card_ms` | `6000` | How long the toast stays, in milliseconds. |
| | `off_index` | `-1` | Fallback mode: the radio index that means Off. `-1` works it out. |
| `[keys]` | `next`, `previous`, `stop`, `shuffle`, `repeat`, `volume_down`, `volume_up`, `card` | see [Keys](#keys) | Windows virtual-key codes, decimal or hex (`0xDD` is `]`). `stop` is play/pause. |
| `[audio]` | `volume` | `0.85` | The station's level, 0 to 1. |
| | `process` | `1` | Fallback mode: `1` plays Spotify's sound through the car effect; `0` leaves it as is and only fades its volume. |
| | `outside_volume` | `0.55` | Fallback mode: the level just outside the car. |
| | `hear_distance` | `18` | Fallback mode: metres from the car at which it fades out. |
| | `car_tone` | `0.7` | Fallback mode: 0 = clean, 1 = full car-speaker sound. |
| | `headphone_tone` | `0` | Fallback mode: the same, for the phone radio on foot. |
| | `fade_ms` | `600` | Fade in and out time, in milliseconds. |
| `[debug]` | `log_radio` | `1` | Log radio changes and the mod's state to `shvi.log`. |

## How it works

- **Station:** on build 1.0.2.1 the mod adds a copy of a game station to the radio wheel, gives it the Spotify name,
  the album cover as its texture and the song as its text, and keeps the game's own music for it silent.
- **Audio:** a small helper program, embedded in the plugin and started by it, captures the Spotify app's sound with
  Windows' process loopback. Spotify's own output is turned down to -80 dB meanwhile, so you only hear the copy the
  mod feeds into the game's audio mixer, where the car and distance effects apply. When the game stops pulling
  audio (pause menu, map, a hitch) the helper crossfades to playing it directly, and back.
- **Control and song info:** Windows' media controls (SMTC), the same interface the volume flyout and the Xbox Game
  Bar use. The mod reads the title, artist, album, cover and position, and sends play, pause, next, previous,
  shuffle and repeat.
- **Text:** the panel uses DirectWrite with system font fallback. The wheel's Latin text comes from a Unihan-based
  kanji reading table (Japanese and Chinese) and Windows' ICU (`icu.dll`) for other scripts.

## Troubleshooting and FAQ

All the mod's log lines start with `spotify-radio:` in `shvi\shvi.log`.

**There is no Spotify station on the wheel.**
Look for `unsupported game build` in the log: your build is not 1.0.2.1 / `b99f876b74d4a77f`, so the fallback mode
runs (tune the radio to Off). Also check that `game_station = 1` in the ini, and that `keystone list` shows the mod
as `ok`.

**The station is there but silent.**
Make sure Spotify is playing on this PC, not on a phone or speaker through Spotify Connect. The log's `audio:` lines
say whether the capture started. The game's radio volume setting applies to the station as well.

**Spotify stays quiet after I quit the game.**
The mod restores Spotify's volume when it stops, and on the next start if the game crashed. To fix it straight away,
raise Spotify in Windows' volume mixer.

**Does it need my Spotify account or an API key?**
No. It uses the Spotify app you are already signed in to, through Windows' media controls. The mod makes no network
connections.

**Does it work with Spotify Free?**
It does what the Spotify app does: the mod only presses its buttons. Skips and shuffle follow your plan's limits.

**Can it play another app, like Apple Music or a browser tab?**
Set `app = *` to follow whatever Windows reports as playing, and `name` to rename the station. Only Spotify is
tested.

**Does it work online?**
No. ScriptHook VI runs plugins in story mode only.

**A key does nothing, or clashes with another mod.**
Most keys only act while the Spotify station plays. Rebind them in `[keys]` with
[virtual-key codes](https://learn.microsoft.com/windows/win32/inputdev/virtual-key-codes).

**Song titles in Japanese (or another script) look odd on the wheel.**
The game's wheel font has Latin letters only, so the wheel shows a romanized title. The panel shows the original.

## Screenshots

![Full in-game screenshot from an earlier build: the Spotify station on the wheel and the panel under it](docs/images/ingame.png)

*In-game, taken on an earlier build of the mod, before Japanese titles were supported: the panel shows boxes for the
Japanese title and album, and the wheel's title line is blank. Both are fixed in 1.0.0; the renders show the current
panel.*

| Paused | No cover art |
|---|---|
| ![Panel while paused](docs/images/player-paused.png) | ![Panel for a song without cover art](docs/images/player-noart.png) |

*Offline renders of the panel code.*

## Building from source

Requirements: Windows, Visual Studio 2022 or newer with the x64 C++ tools, CMake 3.24 or newer, Git, and the
[ScriptHook VI SDK 0.4.0](https://github.com/modpapi/scripthook-vi/releases/tag/v0.4.0) unpacked somewhere.

```bat
set SHVI_SDK=C:\path\to\shvi-sdk-0.4.0
build.cmd
```

This builds Release, runs the tests, and leaves the plugin at `build\shvi\plugins\spotify_radio.asi`. The UI library
[shadcn-vi](https://github.com/dazacode/shadcn-vi) is taken from `..\shadcn-vi` if you have it checked out there, and
otherwise downloaded (v1.0.0) by CMake. See [CONTRIBUTING.md](CONTRIBUTING.md) for the details, the tests and the
generated files.

## Credits

- The station engine (`src/engine/`) is a C++ port of
  [c4k3ss/GTA-VI-Spotify-Radio](https://github.com/c4k3ss/GTA-VI-Spotify-Radio) (MIT), which credits
  [VI-Patch](https://github.com/ZiZc3/VI-Patch) for the wave-player method.
- Kanji readings: the [Unicode Han Database (Unihan)](https://www.unicode.org/charts/unihan.html), Unicode License V3.
- UI: [shadcn-vi](https://github.com/dazacode/shadcn-vi) (MIT).
- [ScriptHook VI](https://github.com/modpapi/scripthook-vi) and [Keystone](https://github.com/dazacode/keystone).
- Spotify Radio itself is written and maintained by [dazacode](https://github.com/dazacode).

Licence texts are in [THIRD_PARTY.md](THIRD_PARTY.md).

## Licence

GPL-3.0-or-later. See [LICENSE](LICENSE).

## Disclaimer

This is an unofficial fan project. It is not affiliated with, endorsed by or sponsored by Spotify, Rockstar Games or
Take-Two Interactive. "Spotify" and "Grand Theft Auto" are trademarks of their owners. The mod is for story mode only
and contains no game files; you need your own copy of the game.
