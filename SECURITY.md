# Security policy

## Supported versions

Fixes go into the latest release only.

| Version | Supported |
|---|---|
| 1.x (latest) | Yes |
| < 1.0 | No |

## Reporting a vulnerability

Report it privately through GitHub: open the repository's **Security** tab and choose **Report a vulnerability**
(<https://github.com/dazacode/gta6-spotify-radio/security/advisories/new>). Please do not open a public issue.

Include what you found, the version or commit, and steps to reproduce it. You will get a reply within 7 days. Once a
fix is ready it is published with an advisory that credits you, unless you prefer otherwise.

## Scope

In scope, in this repository's code:

- the helper process the plugin writes and starts (`spotify_radio_audio.exe`) and the shared memory between the two;
- files the mod writes or reads: `spotify_radio.ini`, the album-art cache, `restore.txt`;
- parsing of data from Windows' media controls (titles, artists, cover images);
- memory safety in the station engine (`src/engine/`).

Out of scope: ScriptHook VI itself (report to [modpapi/scripthook-vi](https://github.com/modpapi/scripthook-vi)),
Keystone, the game, the PC runtime, and Spotify.
