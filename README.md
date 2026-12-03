# Podcasts for Miyoo Mini Plus

A podcast player for the Miyoo Mini Plus running **OnionOS**. It reads
subscriptions and listening progress from a **gpodder** server and plays the
feeds served by **MinusPod**. Written in C with SDL 1.2.

**Status:** version 1. Tested with a mock gpodder/feed server and under ARM
emulation. Not yet verified on real hardware, against gpodder.net, or against a
live MinusPod. OnionOS and gpodder.net are assumptions; the server is
configurable.

## Contents
1. [Features](#features)
2. [Build](#build)
3. [Install](#install)
4. [Configure](#configure)
5. [Controls](#controls)
6. [Develop and test](#develop-and-test)
7. [Project layout](#project-layout)
8. [Architecture](#architecture)
9. [Sync, downloads and playback](#sync-downloads-and-playback)
10. [Changing things](#changing-things)
11. [Limits and troubleshooting](#limits-and-troubleshooting)
12. [Licenses](#licenses)

## Features
- Podcasts, Latest, Archive, Downloads and Playing tabs; episode descriptions
- Archive: your favourites list, saved in your gpodder account
- Reopens on your last episode, paused where you left it
- Stream while saving, background downloads with resume, cancel and delete
- Seek, skip, 5-minute jumps, resume position, speed 0.8x-2x with pitch kept
- Sleep timer, auto-play next, screen off while playing, with a lower CPU clock and
  no automatic syncs to save battery
- gpodder sync of subscriptions, positions and played state; offline queue

## Build

### Option A: Docker (Linux, macOS, Windows)
From the project folder:

    docker build -t miyoo-podcasts .
    docker run --rm --platform linux/amd64 -v "$PWD":/work miyoo-podcasts make

In Windows PowerShell use `-v "${PWD}:/work"`. On Apple Silicon the x86-64 image
runs emulated, so it is slower. On Linux the files in `build/` are owned by root;
add `-u $(id -u):$(id -g)` to avoid that.

### Option B: x86-64 Linux or WSL2 (Debian 12+ / Ubuntu 24.04+)

    sudo apt update
    sudo apt install make gcc curl xz-utils zip
    make toolchain      # downloads about 270 MB into toolchain/, checks SHA-256
    make                # builds and packages

If you already have the toolchain: `make TC=/path/to/miyoomini-toolchain`.
The compiler binaries are x86-64, so ARM hosts need Option A.

### Option C: GitHub Actions
Push the project to a GitHub repository with this folder as its root, including
`libs/` and `.github/`. `.github/workflows/build.yml` runs on pushes to `main`,
pull requests, `v*` tags and manually (**Actions > Build > Run workflow**).

- Runs the desktop tests and, as a separate job, the ARM build.
- Download `Podcasts-MiyooMiniPlus.zip` or `Podcasts-update.zip` from the
  **Artifacts** section of the run.
- A tag such as `git tag v1.1 && git push origin v1.1` also publishes a release
  with both zips, once tests and build pass.
- The first run downloads the toolchain; later runs reuse the cache.

### Output
`build/Podcasts-MiyooMiniPlus.zip` (new install) and
`build/Podcasts-update.zip` (upgrade, keeps your settings).

| Target | Does |
|---|---|
| `make` / `make package` | ARM build plus install zip |
| `make device` | ARM binary only (`build/podcasts`) |
| `make host` | Desktop build with sanitizers and test hooks |
| `make run` | Desktop build, then run it in `build/run/` |
| `make test` | End-to-end tests on the desktop build |
| `make toolchain` | Download the cross compiler |
| `make clean` | Remove `build/` |

Keep the project in a path without spaces.

## Install
1. Unzip `Podcasts-MiyooMiniPlus.zip` onto the **root of the SD card**, giving
   `App/Podcasts/`.
2. Edit `App/Podcasts/config.ini` on a computer: set `username` and `password`.
3. Put the card back, connect Wi-Fi, open **Apps > Podcasts**.

**Updating:** use `Podcasts-update.zip`, which leaves out `config.ini`, and unzip
it over the SD card. The full install zip would replace your settings with blank
ones. Neither touches `data/` or `downloads/`.

Before first use:
- MinusPod's `BASE_URL` defaults to `http://localhost:8000`, which the handheld
  cannot reach. Set it to the server's LAN address, e.g.
  `http://192.168.1.50:8000`, and subscribe in gpodder using that address. A
  VPN-only address works only if the handheld is on that VPN.
- Enable Onion's network time sync. HTTPS needs a roughly correct date.

## Configure
`config.ini`, one `key = value` per line; `#` starts a comment line.

| Key | Default | Meaning |
|---|---|---|
| `server` | `https://gpodder.net` | gpodder API base URL |
| `username`, `password` | empty | Account (stored as plain text) |
| `device` | `miyoo-mini-plus` | Device ID in your account |
| `feed_filter` | empty | Only subscriptions whose URL contains this text |
| `skip_back` / `skip_forward` | 10 / 30 | Seconds |
| `max_episodes` | 100 | Episodes listed per feed (minimum 5) |
| `sync_minutes` | 15 | Automatic sync interval; 0 = start and menu only |
| `auto_play_next` | 1 | Continue with another downloaded episode |
| `auto_delete_played` | 0 | Delete a download when it finishes |
| `verify_tls` | 1 | 0 disables certificate checks (self-signed servers; unsafe elsewhere) |
| `rotate` | 0 | Rotate the picture 180 degrees |
| `screen_off_mhz` | 600 | CPU clock while playing at 1.0x with the screen off; 0 = never change it |

Once you change auto-play or rotation in the menu, `data/prefs` overrides the
`config.ini` values for those two.

## Controls
| Where | Button | Desktop key | Action |
|---|---|---|---|
| Anywhere | L1 / R1 | E / T | Switch tab |
| Anywhere | L2 / R2 | Tab / Backspace | Skip back / forward |
| Anywhere | START | Enter | Menu (on Playing: add/remove Archive) |
| Anywhere | SELECT | Right Ctrl | Screen off / on |
| Anywhere | MENU | Esc | Quit prompt |
| Lists | A | Space | Open / play |
| Lists | B | Left Ctrl | Back |
| Lists | X | Left Shift | Episode options, including Archive |
| Lists | Y | Left Alt | Download, or delete / cancel |
| Lists | Left / Right | arrows | Page |
| Playing | A | Space | Play / pause |
| Playing | Left / Right | arrows | Skip |
| Playing | Up / Down | arrows | 5 minutes forward / back |
| Playing | X / Y | Shift / Alt | Speed / sleep timer |

With the screen off, A, B or SELECT wake it; L2/R2 still skip. Volume and
brightness use Onion's buttons. List marks: `*` unplayed, `>` playing, `||` paused.

## Develop and test
    sudo apt install gcc make python3 ffmpeg libsdl1.2-dev libsdl-ttf2.0-dev libcurl4-openssl-dev
    make run     # window on your desktop; edit build/run/config.ini first
    make test    # needs port 8765 free

libcurl 7.85 or newer is required. In Docker, use `make test` the same way as
`make`; `make run` needs a display. The desktop build uses your system's SDL, so
screen and audio behaviour on the handheld still need checking there.

`make test` starts `test/mock.py`, then drives the app through a script and
checks resume, skip, pause, uploaded actions, deletion, the Archive and the power saving (stand-ins for
`cpuclock`, set with `PP_CPUCLOCK`, `PP_GOVERNOR`, `PP_CPUSTATE`, `PP_SYNC_SECONDS`). Script commands
(see `test/hooks.inc`, read from the file named by `PP_SCRIPT`):
`wait MS`, `key NAME` (up down left right a b x y l1 r1 l2 r2 start menu),
`screen on|off`,
`shot FILE.bmp`, `info LABEL`.

## Project layout
    src/app.h        shared types and function declarations
    src/main.c       screens, drawing, button handling, startup and exit
    src/util.c       logging, config, dates, episode IDs, URL matching
    src/store.c      library in memory, state file, action queue, deletion
    src/feed.c       RSS parser
    src/net.c        HTTP (libcurl) and the download worker
    src/gpodder.c    gpodder API client and sync worker
    src/player.c     MP3 decode, seek index, speed control, audio output
    src/power.c      CPU clock while the screen is off (Onion's cpuclock)
    third_party/     minimp3, cJSON, curl 8.1 headers
    libs/            prebuilt ARM libraries to link against
    assets/          files copied into the app folder
    scripts/         toolchain download
    test/            mock server, test driver, test runner

## Architecture
Four threads plus SDL's audio callback:

| Thread | Job |
|---|---|
| Main | Input, drawing, `player_tick()` (end of episode, sleep, autosave) |
| Sync (`gpodder.c`) | Full sync and action uploads |
| Download (`net.c`) | One transfer at a time; the playing episode goes first |
| Decoder (`player.c`) | File to MP3 decode to time stretch to resample to ring buffer |

Rules to keep when editing:
- `G.lock` guards feeds, episodes, pending actions and status. It is not
  recursive. Don't call `set_status()` or `http_request()` while holding it.
- Refer to episodes across lock releases by `uid`, not by pointer: a feed
  refresh can free them.
- `store_save()` takes its own lock then `G.lock`; never call it holding `G.lock`.
- In the player, take `ctl` before `ring_lock`.
- Call `player_*` control functions from the main thread, without `G.lock`.

Files created on the device, inside `App/Podcasts/`:

| Path | Content |
|---|---|
| `data/state.json` (`state.bak`) | Library, positions, queue, sync cursor |
| `data/prefs` | `rotate auto_play_next` |
| `downloads/<uid>.mp3` | Finished download |
| `downloads/<uid>.mp3.part`, `.part.url` | Partial download and its source URL |
| `log.txt` | Log of the last run |

## Sync, downloads and playback
**gpodder endpoints** (HTTP Basic auth, sent to the sync server):

| Request | Use |
|---|---|
| `POST /api/2/devices/{user}/{device}.json` | Register device |
| `GET /subscriptions/{user}.json` | All subscriptions |
| `GET /api/2/devices/{user}.json`, `GET /api/2/subscriptions/{user}/{device}.json` | Fallback if the above is missing |
| `GET /api/2/episodes/{user}.json?since=N&aggregated=true` | Remote progress |
| `POST /api/2/episodes/{user}.json` | `play`, `new`, `download`, `delete` actions, 100 per batch |

Full sync order: subscriptions, upload queue, Archive, refresh feeds, apply
remote actions. The newest timestamp wins. The cursor advances only if all feeds
loaded. An episode counts as played within 30 s of the end or at 98%. Remote
downloads and deletes never touch local files. A batch answered with HTTP 400 is
dropped so it cannot block the queue. The queue holds up to 1000 actions. The
clock offset comes from the sync server's `Date` header.

**Episode matching:** the ID is a hash of feed URL and GUID. Remote actions also
match by audio URL ignoring the query string and a `-vN` suffix, since MinusPod
changes URLs when it re-cuts audio.

**Downloads:** resume by HTTP range if the URL is unchanged. HTTP 503/429 waits
for `Retry-After` (default 60 s), which covers MinusPod still processing. Other
4xx stops at once; network and server errors back off and stop after 6 tries.
Downloads won't start with under 100 MB free.

**Playback:** frame offsets are indexed for accurate seeking, including in
partial files. Speed uses WSOLA time stretching. Output is 48 kHz stereo through
OSS, redirected to Onion's audio server by `libpadsp.so` (set in `launch.sh`).
Position is saved about every 15 s; actions upload after a pause or episode
change. Auto-play picks the next newer downloaded, unplayed episode of the same
show, otherwise the newest from any show.

## Power saving
With the screen off and audio playing:
- The backlight is switched off and the picture is no longer drawn; the main
  loop runs every 120 ms instead of 25 ms.
- The decoder keeps four seconds of audio ready and sleeps until two seconds
  are left, so it wakes about once every 1.5 s instead of 100 times a second. It
  wakes at once for seeks, pause and speed changes.
- Automatic syncs wait (an explicit sync, pause and episode change still upload).
  The first one runs as soon as the screen turns on or playback stops.
- After 5 s, the CPU clock goes down to `screen_off_mhz` (default 600), only at
  1.0x because time stretching needs the speed. It uses Onion's `cpuclock` tool
  in the way Onion's own power saving does (save the clock and governor, set
  the clock, later `cpuclock <old>` and write the governor back). It is restored
  when the screen turns on, playback stops or changes speed, and on exit; the
  saved values are also in `/tmp/podcasts_cpu` so `launch.sh` can restore them if
  the app is killed. If the audio runs dry at the lower clock, the app goes back
  to the normal clock and doesn't lower it again that session. Set
  `screen_off_mhz = 0` to turn this off, or try a higher value if you hear gaps.

The clock and sync parts are not measured on a real device. Compare battery
drain per hour of screen-off listening before and after.

## Archive (favourites)
Add an episode with **X > Add to Archive**, or **START** on the Playing tab.
Archived episodes show a star, appear in the Archive tab (newest first), stay
listed after leaving the feed, and are skipped by "Delete all played" and
`auto_delete_played`. You can still delete their downloads one at a time.
Archiving does not download an episode.

gpodder has no archive action, so the list is stored as JSON under the key
`miyoo_archive` in the account-scope **Settings API**:
`GET` / `POST /api/2/settings/{user}/account.json`. Each entry holds `podcast`,
`episode`, `guid`, `title`, `podcast_title`, `published`, `duration`,
`archived` (0/1) and `changed` (time). Entries are merged, newest change wins;
removals stay in the list with `archived: 0`. Other settings are left alone.

- Only this app reads the list. The gpodder.net website and apps such as
  AntennaPod or gPodder desktop do not show it.
- Episodes starred on the gpodder.net website are imported
  (`GET /api/2/favorites/{user}.json`), unless already removed here.
- gpodder.net's server code supports the Settings API. oPodSync answers "Not
  implemented", so there the Archive stays on the device and the status line
  says so.
- Two devices uploading at the same moment can overwrite each other; the next
  sync merges them again.

## Changing things
| To change | Edit |
|---|---|
| Button mapping | `K_*` defines in `src/main.c` |
| Colours, layout | `render()` and `draw_*()` in `src/main.c` |
| Font, icon, app name | `assets/font.ttf`, `icon.png`, `config.json` |
| Speed steps | `cycle_speed()` in `src/main.c` |
| Sleep timer steps | `player_cycle_sleep()` in `src/player.c` |
| New config key | `Config` in `app.h`, `config_load()` in `util.c`, `assets/config.ini` |
| New source file | add to `SRC` in `Makefile` |
| Another audio format | decoder and frame index in `src/player.c` |
| Another sync API | `src/gpodder.c` |

## Limits and troubleshooting
- The Archive holds episodes, not whole podcasts.
- MP3 only. No in-app subscribe/unsubscribe, search or artwork.
- Nextcloud GPodder Sync uses a different API and is not supported.

| Symptom | Check |
|---|---|
| "login rejected" | Username and password |
| Feeds fail to load | MinusPod address reachable from the handheld; `BASE_URL` |
| HTTPS errors | Device date; self-signed certificate (`verify_tls`) |
| Audio gaps with the screen off | Raise `screen_off_mhz` or set it to 0 |
| Picture upside down | START > Rotate screen 180 |
| No sound or app won't open | `App/Podcasts/log.txt` |
| `Toolchain not found` | `make toolchain` or pass `TC=` |

## Licenses
Notices for the bundled components are in `assets/LICENSES.txt`. The libraries
in `libs/` are prebuilt binaries from the
[OnionOS repository](https://github.com/OnionUI/Onion) (commit `07505ea`, under
`static/build/miyoo/lib` and `static/build/.tmp_update/lib`). Only libcurl,
libssl and libcrypto are shipped with the app; the rest are used for linking, and
the device's own copies run. Check their terms before redistributing. The code in
`src/` has no license file yet; add one if you publish it.

Other sources: [toolchain](https://github.com/shauninman/miyoomini-toolchain-buildroot) v0.0.3,
[minimp3](https://github.com/lieff/minimp3), [cJSON](https://github.com/DaveGamble/cJSON),
[curl](https://github.com/curl/curl) 8.1.0 headers.
