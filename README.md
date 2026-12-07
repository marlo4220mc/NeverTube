<div align="right">
  <b>English</b> · <a href="README.es.md">Español</a>
</div>

<p align="center">
  <img src="https://marlo4220mc.github.io/NeverTube/banner-en.png" alt="NeverTube — Lightweight. Fast. No limits." width="100%">
</p>

<p align="center">
  <a href="https://github.com/marlo4220mc/NeverTube/releases"><img src="https://img.shields.io/github/v/release/marlo4220mc/NeverTube?color=fa011b&label=Release&style=flat-square" alt="Release"></a>
  <img src="https://img.shields.io/badge/Platform-Windows%20%7C%20Linux-181818?style=flat-square&logo=linux&logoColor=white" alt="Platform">
  <img src="https://img.shields.io/badge/Qt-5.15%20%2B%20C%2B%2B17-41CD52?style=flat-square&logo=qt&logoColor=white" alt="Qt5">
  <img src="https://img.shields.io/badge/No-Electron-red?style=flat-square" alt="No Electron">
  <img src="https://img.shields.io/badge/License-GPL--3.0--or--later-262626?style=flat-square" alt="License">
</p>

# NeverTube

**NeverTube** is a lightweight YouTube client for Windows (7 / 10 / 11) and Linux, built with Qt5 and C++17. It streams directly from YouTube's unofficial web API — no browser, no Electron, and on Linux no bundled runtime: the packages are about 1 MB and pull their dependencies from the distribution's own repositories.

## Features

**Playback**

- **Two playback engines**: libmpv on Linux, Windows x64 and Windows 10 x86, and a from-scratch FFmpeg/libav engine for Windows x86 (Win7)
- Startup hardware probe (AV1 / VP9 / H.264) that picks the codec profile the machine really decodes, and steps down by itself when a profile ends up decoding in software
- Live streams (badge on the thumbnail and live player mode), synthetic AV1 over HLS, resume where you left off
- "Up next" queue seeded with YouTube radio (Music-style mix) or static suggestions, shuffle and repeat, mini player
- Shortcuts: `Space` / `K` play-pause, `J` / `L` ±10 s, `←` / `→` ±5 s, `N` next, `P` previous (restarts first if you are past 5 s), `↑` / `↓` volume, `M` mute, `F` fullscreen, `D` download menu
- Automatic recovery from gated YouTube sessions (403s): re-resolve in a fresh session and, as a last resort, restart with the last video

**Browsing**

- Home with Continue watching, New from your subscriptions, Recommended and Discover (the radios generated from what you play are saved and reused)
- Search with live suggestions; pasting a YouTube link opens that video instead of searching for the text
- Channel pages (videos / shorts / live tabs), playlists, watch history
- Library with subscriptions, playlists and history; the row menu covers watch later, adding to a playlist, sharing and the channel
- Shorts are kept out of the lists (queue, continue watching, discover): the player is 16:9 and a reel in a grid breaks the row

**Downloads** — from the Player button or the Downloads tab

- Resolution submenu with the codec variants and their real size, or audio only
- Byte-range fragments downloaded in parallel and resumable; a 401/403 re-resolves the URLs and continues with what is already on disk
- Muxed with `ffmpeg` as a stream copy (no re-encoding): video as MKV, audio as MP3 (M4A when the ffmpeg has no MP3 encoder). The Windows installers ship their own ffmpeg
- One download at a time, with video and audio as separate entries; per-row progress and speed, pause / resume, retry, delete (optionally the file), open folder, pause all / resume all
- Default folder `Downloads/NeverTube` (configurable), 1–16 connections (8 is the measured optimum), and while a video plays the download lowers its own thread priority so the player keeps its frames

**Interface**

- Grid (4 / 5 / 6 columns) and list views, three thumbnail sizes, seven accent colors, hot language switching (English / Spanish; a new language is one JSON file in `localization/`)
- One instance per user: a second launch (a link, a `--download`) hands its arguments to the running window instead of opening a second copy of the database

## Download

The builds are on the [Releases](https://github.com/marlo4220mc/NeverTube/releases) page, all from the same commit, with `SHA256SUMS.txt` next to them (`sha256sum -c SHA256SUMS.txt` verifies a download). Every asset is produced by `.github/workflows/release.yml`; what the pipeline does and how a release is cut is in [`docs/release/README.md`](docs/release/README.md).

Linux packages are x86_64 only.

| Format | Target | File |
|---|---|---|
| `.deb` | Ubuntu 22.04 / Mint 21 / Debian 12 | `NeverTube-<version>-Ubuntu-22.04-amd64.deb` |
| `.deb` | Ubuntu 24.04 / Mint 22 / Debian 13 | `NeverTube-<version>-Ubuntu-24.04-amd64.deb` |
| `.rpm` | Fedora (RHEL-family with matching sonames) | `NeverTube-<version>-Fedora-x86_64.rpm` |
| pacman | Arch Linux | `NeverTube-<version>-Arch-Linux-x86_64.pkg.tar.zst` |
| Flatpak | any distribution, including the immutable ones | `NeverTube-<version>-Linux-Flatpak.flatpak` |
| OSTree repo | `flatpak update` from a hosted repo | `NeverTube-<version>-Linux-Flatpak-Repo.tar.gz` |
| setup.exe | Windows 10 / 11 (x64) | `NeverTube-<version>-Windows-10-11-x64-Setup.exe` |
| setup.exe | Windows 10 / 11 (x86) | `NeverTube-<version>-Windows-10-11-x86-Setup.exe` |
| setup.exe | Windows 7 / 8 (x86) | `NeverTube-<version>-Windows-7-8-x86-Setup.exe` |

There are **two `.deb`** on purpose: 24.04 renamed the Qt5 runtime packages to the `t64` ones and ships FFmpeg 6.1, so a package built on 22.04 cannot install there and vice versa. They are the same program built against each base.

### Install

- Debian / Ubuntu: `sudo apt install ./NeverTube-<version>-Ubuntu-24.04-amd64.deb` — apt installs the declared dependencies automatically. On **Ubuntu 22.04 (jammy) and 24.04 (noble)** the package also configures the project's signed APT repository: it installs `/usr/share/keyrings/nevertube-archive-keyring.gpg` (the public key) and writes `/etc/apt/sources.list.d/nevertube.list` with `signed-by=`, so the next `apt update && apt upgrade` receives the new versions. The postinst needs **no network** and does not run `apt update` itself; on any other distribution (Debian, Fedora, an Ubuntu that is neither 22.04 nor 24.04) it prints one warning and leaves apt alone, and uninstalling the package removes the source it added.
- Fedora: `sudo dnf install ./NeverTube-<version>-Fedora-x86_64.rpm` — dnf resolves the soname requirements (`ffmpeg-free`, or RPM Fusion's ffmpeg if already installed).
- Arch: `sudo pacman -U NeverTube-<version>-Arch-Linux-x86_64.pkg.tar.zst`, or add the project's signed repository so `pacman -Syu` keeps it updated (the temporary channel while the AUR keeps its registrations closed: there is no `nevertube` package in the AUR):
  ```sh
  curl -fsSL https://marlo4220mc.github.io/NeverTube/pacman/key.asc -o /tmp/nevertube.asc
  sudo pacman-key --add /tmp/nevertube.asc
  sudo pacman-key --lsign-key D22DB9BBE7F4EF8FDD13CC9805A7DDE36DCDD33F
  printf '[nevertube]\nSigLevel = Required DatabaseOptional\nServer = https://marlo4220mc.github.io/NeverTube/pacman/x86_64\n' | sudo tee -a /etc/pacman.conf
  sudo pacman -Syu && sudo pacman -S nevertube
  ```
  The repository is published by `.github/workflows/publish-repos.yml` (see [`docs/release/README.md`](docs/release/README.md), section 6).
- Flatpak: `flatpak install --user https://marlo4220mc.github.io/NeverTube/flatpak/io.github.marlo4220mc.NeverTube.flatpakref` — one command adds the signed repository and installs the app, so `flatpak update` keeps it current. Alternatively, install the single-file bundle (`flatpak install --user NeverTube-<version>-Linux-Flatpak.flatpak`), which also configures the repository and signature automatically. Permissions, updates and the manual checks are in `packaging/linux/flatpak/README.md`.
- Windows: run the setup for your system — `NeverTube-<version>-Windows-7-8-x86-Setup.exe` (32-bit Windows 7 / 8 / 8.1), `NeverTube-<version>-Windows-10-11-x86-Setup.exe` (32-bit Windows 10/11) or `NeverTube-<version>-Windows-10-11-x64-Setup.exe` (64-bit Windows 10/11). Each one refuses the other two and tells you which to use; they install the VC++ redistributable they need. The installers are not code-signed, so SmartScreen warns on first run.

The binary is `nevertube`. On Linux the `.desktop` entry and the icons are installed in the `hicolor` theme, so the app shows up in the menu named **NeverTube**.

### Build from source

```sh
cmake -B build && cmake --build build
```

Dependencies: Qt5 (Core, Gui, Widgets, Network, Sql), OpenGL, libmpv. The Windows 7 x86 build uses the vendored FFmpeg package in `third_party/ffmpeg-win32/` (see `BUILD_WINDOWS.md`); downloads need the `ffmpeg` **command line** at runtime (the Linux packages declare it, the Windows installers ship it).

Offline regression tests (no network, no GPU) — 23 of them, one per subsystem:

```sh
./build/nevertube --selftest-db        # repositories and SQLite
./build/nevertube --selftest-grid      # grid geometry
./build/nevertube --selftest-theme     # QSS and selection palette
./build/nevertube --selftest-i18n      # language catalogs
./build/nevertube --selftest-download  # download plan
```

The full list, with what each one covers, is in `AGENTS.md`.

## Command line

```
nevertube                            # the app
nevertube --search <query>           # search at startup
nevertube --channel <channelId>      # open a channel
nevertube --playlist <playlistId>    # open a YouTube playlist
nevertube <youtube-url>              # play a video
nevertube --download <videoId> [height|audio]
nevertube --pause-download <videoId>
nevertube --resume-download <videoId>
nevertube --play-local <file>        # play a downloaded file
nevertube --downloads | --library    # open that page
```

## Limitations

- Windows x86 (Win7): no AV1 (neither hardware nor software decoding); the codec profile tops out at `h264-hw` (DXVA2). The x86 setup refuses to install on 64-bit Windows 10/11 and points to the x64 build, where the same machine would do better.
- Windows x64: the default `d3d11va-copy` path uses more CPU; an experimental zero-copy mode (`NEVERTUBE_ANGLE=1`, ANGLE + `d3d11-egl`) is opt-in.
- Linux packages are x86_64 only.
- The app uses YouTube's unofficial web API to resolve streams and live status. This project is not affiliated with, endorsed by, or officially connected to YouTube or Google.

## Support the project

<p align="center">
  <img src="docs/assets/heart-support.png" alt="Support NeverTube" width="130"><br>
  <b>Enjoying NeverTube?</b><br>
  Leave a star ⭐ on the repository, share it with friends, or help support future development!
</p>

## Disclaimer & Limitation of Liability

- **Alpha software notice:** NeverTube is in active development (Alpha stage). The software is provided **"AS IS", WITHOUT WARRANTY OF ANY KIND**, either expressed or implied, including but not limited to the implied warranties of merchantability, fitness for a particular purpose, or non-infringement.
- **Limitation of liability:** In no event shall the authors, maintainers, or copyright holders be liable for any direct, indirect, incidental, special, exemplary, or consequential damages (including, but not limited to, loss of data, system disruption, hardware failure, or lost profits) arising in any way out of the use or inability to use this software, even if advised of the possibility of such damage. You use this application entirely at your own risk.
- **Third-party services & trademarks:** NeverTube is an independent project and is **not affiliated with, endorsed by, sponsored by, or officially connected to YouTube, Google LLC, or Alphabet Inc.** "YouTube" is a registered trademark of Google LLC. Users are solely responsible for complying with applicable local laws and third-party terms of service.

## License

GPL-3.0-or-later. Third-party components keep their own licenses: Qt5 (LGPL-3.0), libmpv (LGPL-2.1+), FFmpeg (LGPL-2.1+), LAME (LGPL-2.0, the MP3 encoder of the Windows ffmpeg), Material Symbols icon geometry (Apache-2.0), OpenSSL (Apache-2.0).
