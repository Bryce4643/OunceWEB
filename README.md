<p align="center">
  <img src="assets/ounceweb-logo.png" alt="OunceWEB" width="160">
</p>

<h1 align="center">OunceWEB</h1>

**A touch- and controller-friendly Chromium web browser for the Nintendo
Switch 2, with a background downloader.**

OunceWEB is built on [Chromium NX](https://github.com/shodowlo/chromium-nx),
which runs Debian's Chromium on the console through the Linux kernel as a
library (LKL). OunceWEB adds its own controls, menus and keyboard, website
shortcuts for hbmenu, extensions, and downloads that keep going after you
close the browser.

This is experimental software. Keep a backup of your SD card.

## Screenshots

| | |
|---|---|
| ![The + menu](assets/screenshots/menu.png) | ![The keyboard](assets/screenshots/keyboard.png) |
| The + menu | The built-in keyboard |
| ![Every download asks first](assets/screenshots/confirm.png) | ![Downloads](assets/screenshots/downloads.png) |
| Every download asks first, and you pick the folder | Downloads keep going in the background |
| ![Themes](assets/screenshots/themes.png) | ![Home](assets/screenshots/home.png) |
| Ten colour themes | Home: search, your sites and shortcuts |

## What you need

- A Switch 2 running [kaiHEN](https://github.com/ouncebrew/kaihen). Stock
  kaiHEN works; no modified kaiHEN is needed.
- About 500 MB free on the SD card.

## Install

1. Download `OunceWEB.zip` from the
   [latest release](../../releases/latest).
2. Copy its folders to the root of your SD card:
   - `switch/ounceweb/ounceweb.nro`: the browser.
   - `kaihen/plugins/nx2dl.nso`: the downloader plugin, which keeps
     downloading in the background. (Newer kaiHEN versions move it into
     `kaihen/plugins/nx2dl/` by themselves.)
3. Reboot into kaiHEN, then start OunceWEB from hbmenu.

The first start downloads Chromium's image (`chromium-full.ext4`, about
411 MB) into `switch/ounceweb/`.

If you used Chromium NX before, OunceWEB moves your settings and
extensions out of `switch/chromium-nx/` the first time it starts.

## Controls

| Button | In the browser | With the keyboard open |
|---|---|---|
| Left stick | Move the pointer | Move between keys |
| Right stick | Scroll | Move between keys |
| A | Click | Press the key |
| B | Back (closes a tab a site opened) | Hide the keyboard |
| Y | Open the keyboard | Backspace |
| X | Reload | Space |
| L / R | Tab to the left / right | Move the text cursor |
| ZL | | Shift |
| ZR | Right click | Enter |
| Left stick press | | Caps Lock |
| + | The menu | Move the keyboard up or down |

Touch works everywhere, with pinch to zoom.

## Features

- **The full Chromium browser** (Chromium 156): tabs, a profile that keeps
  your logins, sound, and hardware video. YouTube works.
- **A built-in keyboard** in the SteamOS style. It types straight into the
  page and follows the colour theme.
- **The + menu**: Home (your sites and search), Downloads, Themes, Settings
  and Quit to hbmenu.
- **Themes**: ten colour themes, most inspired by Nintendo games.
- **Website shortcuts for hbmenu**: Home > Add to hbmenu makes an NRO with
  the site's icon, so the site opens straight from hbmenu.
- **Downloads** through the nx2dl plugin:
  - Every download asks first, so a site can't save files on its own.
  - You choose the folder each download goes to.
  - A ring in the top-right corner fills up as files download.
  - Downloads keep going after you close the browser, and while you play a
    game.
  - Pause, resume, and resume after a reboot all work.
- **Extensions**: put a `.crx` or `.zip` in `switch/ounceweb/extensions/`
  and it loads at the next start. Use
  [uBlock Origin Lite](https://github.com/uBlockOrigin/uBOL-home); the
  original uBlock Origin is Manifest V2, which Chromium no longer loads.
- **Built-in ad and tracker blocking** (Settings), including YouTube ads.
- **Browse files** buttons on websites open an SD card file picker.

### Coming soon: an in-game download viewer

An overlay that shows your downloads' progress, speed and time left from
inside any game is on the way. It comes out once the next version of
[Ultrahand](https://github.com/ppkantorski/Ultrahand-Overlay) is
released.

You don't need to wait for it to download in the background. Downloads
already keep going while you play. The overlay only lets you watch them
without leaving the game.

## Files

Everything is in `switch/ounceweb/`:

- `ounceweb.nro`: the browser.
- `chromium-full.ext4`: Chromium's image.
- `profile.ext4`: cookies, history and logins.
- `nx2.ini`: your theme and settings.
- `Downloads/`: the default download folder.
- `extensions/`: your extensions.
- `ounceweb.log`: the last run's log. Please attach it when you report a
  problem.

## Known limits

- JavaScript runs without its JIT compiler, so heavy sites are slower than
  on a PC.
- Netflix and other sites that need Widevine DRM don't play.
- The Chrome Web Store's "Add to Chrome" button doesn't work yet. Install
  extensions from files instead.

## How it works (from Chromium NX)

```
chromium-nx.nro / chromium-nx2.nro
├─ host_nx.c     Horizon side: memory, threads, screen, pad, sound, SD card, network
│                (libnx on the Switch; libounce and OunceVK on the Switch 2)
├─ LKL           Linux as a library: files (ext4 image), sockets, pipes, epoll
├─ gx            runs Linux programs on it, natively (arm64 on arm64)
│  ├─ gelf.c     loads ELF programs        gmem.c  the guest's memory
│  ├─ gsys.c     system calls              tramp.S every svc patched into a jump
│  ├─ wl.c       a Wayland compositor      glwin.c lays windows on the GPU screen
│  ├─ overlay.c  the + menu                cdp.c   Chromium's debugging pipe
│  └─ nat.c      NAT from LKL's network to Horizon's sockets
├─ launcher/     the home screen and updates (the same NRO, before the browser)
└─ guest         Debian's chromium and its libraries; libEGL / libGLESv2 /
                 libasound replaced by small ones that call the host's drivers
```

## Build

Docker containers share the project: one with Debian 12 and
`chromium:arm64` (Chromium's image, the PC test bench), one with devkitPro's
devkitA64 (the Switch), and for the Switch 2 one made from
[ounce-devkit](https://github.com/ouncebrew/ounce-devkit) (libounce and
OunceVK). Each script says at its top how its container is made.

```bash
bash gx/build-lkl.sh             # LKL for the PC bench
bash gx/build-pc.sh              # gx for PC, guest libraries, tests (NO_TESTS=1 to skip)
bash gx/build-chromium.sh        # Chromium's image
bash gx/build-nx.sh              # the Switch's NRO -> gx/dist-nx
SWITCH2=1 bash gx/build-nx.sh    # the Switch 2's NRO -> gx/dist-nx2
```

`gx/tests/run-switch2-like.sh` runs the browser on the PC under the Switch 2's
constraints (no shared memory, no JIT), where a fault has an address.

The version is in `gx/version.h` (major.minor.patch); `scripts/release.py`
publishes a release with both consoles' programs and the image (`--local
<folder>` to try updates without publishing).
The browser's options (`-F` full screen, `-R` portrait, `-M` controls, ...)
are listed in `main()` of `gx/host_nx.c`, where they are read.

## Credits

OunceWEB is a fork of **[Chromium NX](https://github.com/shodowlo/chromium-nx)**
by shodowlo, which did the hard part: Chromium on the Switch and Switch 2.

- **mnnobre** ([mnnobre/lkl-switch](https://github.com/mnnobre/lkl-switch)),
  the original project: Linux as a library inside an NRO.
- [LKL](https://github.com/lkl/linux), [libnx](https://github.com/switchbrew/libnx)
  and devkitPro, [nx-hbloader](https://github.com/switchbrew/nx-hbloader),
  Mesa, and [Chromium](https://www.chromium.org/).
- [ouncebrew](https://github.com/ouncebrew)'s kaiHEN, ounce-devkit,
  libounce and OunceVK.

OunceWEB is GPL-2.0, as Chromium NX is (see `LICENSE`). The Linux kernel
(LKL) is GPL-2.0; the original lkl-switch code is MIT according to its
author. Chromium and its logo are the Chromium Authors'. OunceWEB is not
affiliated with Google or Nintendo.
