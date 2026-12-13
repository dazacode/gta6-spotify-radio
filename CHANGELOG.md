# Changelog

All notable changes to this project are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses
[Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [1.0.0] - 2026-12-12

First public release.

### Added

- Spotify as a real station on the radio wheel, named "Spotify", with the song's album cover as its tile and the
  title and artist in the wheel's own text (GTA VI Xbox build 1.0.2.1, VODKA image `b99f876b74d4a77f`).
- Audio through the game's own mixer: car speakers, distance and the game's radio volume apply. A helper process,
  embedded in the plugin, captures the Spotify app while Windows plays it at -80 dB.
- Seamless playback in the pause menu, the map and during hitches: the mod crossfades to its own output and back.
- Now Playing panel under the radio wheel: cover, title, artist, album, a scrubber with the time left,
  shuffle / previous / play-pause / next / repeat, volume, and key hints that fade out.
- Song toasts in the top right corner.
- Titles in any script: the panel draws Japanese, Korean, Chinese, Cyrillic, Arabic and others with DirectWrite.
  The wheel gets a romanized title: Japanese and Chinese through a kanji reading table built from Unihan,
  other scripts through Windows' ICU.
- Keys for next, previous, play/pause, shuffle, repeat and volume, rebindable in `spotify_radio.ini`.
- Fallback for other game builds: the radio's Off slot plays Spotify, with a car-speaker effect that fades with
  distance from the car.
- Spotify is controlled through Windows' media controls (SMTC): no Spotify login or API key, nothing leaves the PC.

[Unreleased]: https://github.com/dazacode/gta6-spotify-radio/compare/v1.0.0...HEAD
[1.0.0]: https://github.com/dazacode/gta6-spotify-radio/releases/tag/v1.0.0
