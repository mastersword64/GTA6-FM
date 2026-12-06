<p align="center">
  <img src="https://img.shields.io/badge/PS5-Jailbreak_6.02-blue?style=for-the-badge&logo=playstation&logoColor=white" alt="PS5 Jailbreak">
  <img src="https://img.shields.io/badge/GTA_VI-Custom_Radio-orange?style=for-the-badge" alt="GTA VI">
  <img src="https://img.shields.io/badge/MVFG-HDR_Overlay-purple?style=for-the-badge" alt="MVFG">
</p>

<h1 align="center">GTA6-FM v3.0</h1>

<p align="center">
  <b>Custom internet radio & local music player for GTA VI on jailbroken PS5</b><br>
  <i>Full HDR overlay UI composited into the game via MVFG frame generation</i>
</p>

---

## What It Does

GTA6-FM injects a **Custom** station into GTA VI's radio wheel and renders a full interactive overlay directly into the game's HDR frame pipeline via the MVFG mod. Browse your library, manage favorites, view cover art, and control playback — all without leaving the game.

**No game files are modified.** Everything runs in memory and is gone on reboot.

## Features

### Audio
| | |
|---|---|
| **Local Music** | MP3, FLAC, WAV, OGG from `/data/gta6-fm/` and USB drives |
| **Internet Radio** | HTTP streams (Icecast, Shoutcast) via `stations.txt` |
| **M3U Playlists** | Drop `.m3u` files into the data directory |
| **Jellyfin** | Your Jellyfin library or one playlist / album / artist / genre, as the **Jellyfin** folder, with covers |
| **Loudness Normalization** | Per-track LUFS leveling (default -12 LUFS) |
| **Band-Limited Resampler** | Windowed-sinc Kaiser resampling to 48 kHz — no aliasing |
| **Gapless Playback** | Seamless transitions between tracks |
| **Resume Playback** | Remembers last category and track across restarts |
| **Game Radio Output** | `output=radio` (default): plays through the game's own radio stream: car speakers, muffling, radio volume, a parked car keeps playing |
| **Own Station** | `output=radio` + `station=vault`: GTA6-FM is a real station on the wheel with folder / title / artist and button glyphs |
| **Wheel Buttons** | With the wheel open on the station (car or stationary radio): L2 / R2 skip, L3 shuffle on/off |
| **Wheel Album Art** | The station's wheel icon shows the playing Jellyfin track's cover |

### HDR GPU Overlay (MVFG Bridge)
| | |
|---|---|
| **Premultiplied RGBA Canvas** | 512x1024, composited into MVFG's render pipeline |
| **HDR 2:10:10:10 Output** | Native tile-ordered HDR matching the game display |
| **Now Playing Widget** | Floating mini-display with track info and EQ visualizer |
| **Three-Tab Menu** | Folders / Tracks / Settings |
| **Track Browser** | Smooth-scrolling list with cover art, playing indicator (EQ bars), favorite stars |
| **Cover Art** | Per-track thumbnails, category icons, embedded radio icon |
| **Themes** | Custom color themes from `/data/gta6-fm/themes/` |

### Game Integration
| | |
|---|---|
| **Radio Wheel** | Custom station in the GTA VI radio wheel with live song names |
| **Controller Input** | Full DualSense support through MVFG bridge |
| **Coexistence** | Game audio and FM audio play simultaneously |

### Controller Mappings
| Combo | Action |
|-------|--------|
| **R1 + Down** | Open / close FM menu |
| **R1 + Circle** | Pause / Resume |
| **R1 + Right** | Next track |
| **R1 + Left** | Previous track |
| **D-Pad** | Navigate menu and track list |
| **Cross** | Select / Confirm |
| **Circle** | Back |
| **L1 / R1** | Page up / down in track list |
| **Triangle** | Toggle favorite |

All mappings are configurable in `/data/gta6-fm/buttons.txt`.

## Quick Start

### Requirements

- PS5 with jailbreak (goldHEN or equivalent)
- **Custom MVFG** (`ps5-fg-custom.elf`) — included in `release/`. The standard MVFG does not have the fm_bridge overlay support; GTA6-FM requires this custom build for stable HDR overlay compositing
- ELF loader on port 9021
- GTA VI running
- [PS5 Payload SDK](https://github.com/john-tornblom/ps5-payload-sdk) (for building from source)

### Build & Send

```bash
make SDK=/path/to/PS5_PayloadSDK
make send PS5_IP=<your-ps5-ip>
```

### Deploy

Send the custom MVFG **first**, then GTA6-FM:

```bash
# 1. Send custom MVFG (required — do this before GTA6-FM)
cat release/ps5-fg-custom.elf | nc -w5 <PS5_IP> 9021

# 2. Send GTA6-FM
echo 'kill' | nc -w2 -u <PS5_IP> 9112
sleep 2
cat release/gta6fm.elf | nc -w5 <PS5_IP> 9021
```

Pre-built ELFs are in the `release/` folder. Default: PS5 IP `10.0.0.196`, payload port `9021`, control port `9112`.

### Play

1. Start GTA VI
2. Send the payload — wait for "FM injected" notification
3. Get in a vehicle — FM auto-tunes to the **GTA6-FM** station (The Vault's slot; its label shows the folder, e.g. **Jellyfin**). With `station=tuned` tune any station and the music replaces it; with `output=speaker` FM auto-tunes to **Custom**
4. Press **R1 + Down** to open the full overlay menu

With the radio wheel open on GTA6-FM, **L2 / R2** skip and **L3** toggles shuffle; this works at stationary radios too.

## Custom Stations

Upload `stations.txt` to `/data/gta6-fm/` via FTP (port 2121):

```
# One station per line: Name=URL
THE LYNX CLASSIC ROCK=http://rock-lynxradio.radioca.st/stream
90s90s Hits=http://streams.90s90s.de/pop/mp3-192/streams.90s90s.de/
101 SMOOTH JAZZ=http://jking.cdnstream1.com/b22139_128mp3
Bassdrive DnB=http://bassdrive.radioca.st:8702/
```

> **Note:** Only `http://` URLs work. HTTPS is not supported.

Find free stations at [radio-browser.info](https://www.radio-browser.info/).

## Jellyfin

Fill in `/data/gta6-fm/jellyfin.txt` (a template is created on first run; comments go on their own lines):

```
url=http://192.168.1.10:8096
api_key=<key>
```

The **Jellyfin** folder then appears in the Folders tab; on first run it is the one that plays.

| Key | |
|---|---|
| `url` | Server address: plain `http://`, use the IP |
| `api_key` | Jellyfin Dashboard → API Keys |
| `user` | Optional: whose library / playlists (default: first user) |
| `playlist` | Optional: one playlist (name search) instead of the whole library |
| `parent_id` | Optional: any item id (playlist, album, artist, library folder) |
| `genre` | Optional: only this genre |
| `limit` | Max tracks (0 = all, up to 4096) |
| `bitrate` | Transcode bitrate in kbps (default 192) |

The server transcodes each track to MP3. The library plays in album order (or shuffled), a playlist in its own order. Track and album covers come from the server.

## Built-In Stations

<details>
<summary>35 stations across 16 genres</summary>

| Genre | Stations |
|-------|----------|
| 90s Hits | 90s90s Hits, Eurodance Classic |
| 80s Hits | .977 80s, 100% Radio 80, 1000 HITS 80s |
| Pop | Radio 105, FUN Radio |
| Classic Rock | Virgin Radio Classic Rock, THE LYNX CLASSIC ROCK, THE LYNX SUPER 70S |
| Hard Rock / Metal | Hard Rock Heaven, ChroniX Radio Metalcore |
| Grunge | 90s90s Grunge, Studio Brussel |
| Hip Hop / R&B | 2000 FM RnB & Hip-Hop, RDMIX LOVE SONGS |
| Electronic / Dance | Loca FM Urban, Bassdrive DnB, Nightwave Plaza |
| Lo-Fi / Ambient | Lofi 24/7, Ambient Sleeping Pill |
| Jazz | 101 SMOOTH JAZZ |
| Blues | 1.FM Blues |
| Classical | Your Classical Relax |
| Latin / Reggaeton | Los 40 Mexico, Latina Reggaeton, Chocolate FM |
| Reggae | La Grosse Radio Reggae |
| Oldies | Addictive 50s Golden Oldies, Nostalgie New York, J1 Gold Oldies, Radio Caroline |
| Country | .977 Country |
| Bollywood | Hits Of Bollywood |

</details>

## Settings

### In-Overlay Settings Tab

The overlay's Settings tab (D-Pad navigate, Cross to change):

| Setting | Options |
|---------|---------|
| **Order** | Shuffle / Sequential |
| **Theme** | Cycle through installed themes |
| **Widget** | Show / Hide the now-playing widget |
| **Refresh** | Rescan music library |
| **Covers** | Rescan cover art |
| **About** | Version info |

### Config File

Edit `/data/gta6-fm/radio.txt` (auto-created on first run):

```
shuffle=1          # 1 = shuffle / 0 = sequential
volume=35          # 0-100 (speaker output)
output=radio       # radio = through the game's radio / speaker = ShellUI side channel, Custom station
track_notify=0     # 1 = a notification for every song / shuffle change
station=vault      # with output=radio: vault = GTA6-FM is its own wheel station / tuned = plays over the tuned station
```

### Output

- `output=radio` feeds the player's audio into the game's own decoded radio stream (see
  [docs/game-radio.md](docs/game-radio.md)). The game does the rest: the car's speakers and position, door and
  exterior muffling, the radio volume setting, and a car left running keeps playing it.
- `output=speaker` is the original output: a separate audio stub in SceShellUI with the silent **Custom** station.
  The text menu shown without the MVFG bridge is drawn by that stub, so it needs `output=speaker`.

### Station

- `station=vault` (with `output=radio`): the game's hidden station **The Vault** is put on the wheel and becomes the
  GTA6-FM station; its label shows the folder, title and artist, and the controls with the game's button glyphs.
  Other stations play normally. Shuffle (L3, the Settings tab or the `shuffle` command) reorders right away and
  the song keeps playing.
- `station=tuned`: no station of its own; the music replaces whichever station is tuned.

## Remote Control

Send UDP to your PS5 on port `9112` (`9122` if 9112 is taken, e.g. by VI-Patch):

```bash
echo "next" | nc -u <ps5-ip> 9112
```

| Command | Action |
|---------|--------|
| `next` / `prev` | Next / previous track or station |
| `pause` / `resume` | Pause / resume |
| `stop` | Stop player |
| `vol 50` | Set volume |
| `shuffle` | Shuffle on/off (a new order each time it is turned on) |
| `status` / `diag` | Get info |

## Local Music

Upload audio files via FTP to `/data/gta6-fm/` or put them on USB under a `radio/` folder. Supported: MP3, FLAC, WAV, OGG.

## How It Works

```
┌─────────────┐    inject     ┌──────────────┐    kernel     ┌──────────────┐
│  GTA6-FM    │──────────────▶│   GTA VI     │    memory     │  SceShellUI  │
│  (payload)  │  radio wheel  │  (game)      │    writes     │  (audio out) │
│             │  + code caves │              │◀─────────────│              │
│  streams &  │               │  "Custom"    │              │  audio stub  │
│  decodes    │──────────────▶│   station    │              │  48kHz mono  │
│  audio      │   UDP PCM     │   in wheel   │              │  to speakers │
│             │               │              │              │              │
│  renders    │   fm_bridge   │  MVFG reads  │              │              │
│  overlay ──▶│──────────────▶│  tile buffer │              │              │
│  (HDR)      │  shared .bss  │  + composites│              │              │
└─────────────┘               └──────────────┘              └──────────────┘
```

1. Payload loads, waits for GTA VI
2. Injects "Custom" station into the radio wheel
3. Installs code caves for silent audio + station detection
4. Launches audio service inside SceShellUI (which has speaker access)
5. Streams/decodes audio → resamples to 48 kHz → sends to ShellUI stub
6. Updates radio wheel text with current station/song name
7. Renders overlay UI into tile-ordered HDR buffer via `fm_bridge` shared memory
8. MVFG's present thread composites the overlay into every game frame

With `output=radio` steps 4–5 are replaced: the player writes its PCM into the game's own radio stream
(`passthru.c`), and with `station=vault` The Vault is the station on the wheel instead of Custom. See [docs/game-radio.md](docs/game-radio.md).

## Project Structure

```
src/
  player/              Radio player core
    radio.c            Main loop, playlist, commands, resume, notifications
    game.c             GTA VI integration (radio wheel, caves, vehicle, pad input)
    gpu_overlay.c      HDR overlay renderer (menu, track browser, widget, themes)
    cover_art.c        Cover art loader and thumbnail cache
    decoders.c         MP3/FLAC/WAV/OGG (dr_libs + stb_vorbis)
    stream.c           HTTP streaming, ICY metadata, DNS
    jellyfin.c         Jellyfin library / playlist loading, covers
    passthru.c         output=radio: PCM into the game's radio stream
    kwrap.c            serializes the SDK's kernel r/w calls across threads
    wheel_art.c        album art -> BC7 -> the station's wheel icon
    fm_bridge.h        MVFG shared-memory bridge struct definition
    radio_icon_png.h   Embedded radio icon (auto-generated C byte array)
  svc/                 Audio service
    radio_svc.c        Speaker service (runs inside SceShellUI)
    shellui_inject.c   ShellUI code injection + audio stub
    svc_inject.c       Service process launcher
  third_party/         dr_libs, stb_vorbis
```

## Logs

```bash
# Fetch via FTP
curl ftp://<ps5-ip>:2121/data/gta6-fm/radio.log
```

## Station Credits

All built-in stations are free-to-listen internet radio streams. Full credit to:

| Station | Broadcaster |
|---------|-------------|
| 90s90s Hits / Grunge | [90s90s](https://www.90s90s.de/) |
| .977 80s / Country | [dotFM Networks](https://www.977music.com/) |
| 100% Radio 80 | [100% Radio](https://www.100radio.ch/) |
| 1000 HITS 80s | [1000 HITS](https://www.1000hits.com/) |
| Radio 105 | [Radio 105](https://www.105.net/) |
| FUN Radio | [FUN Radio](https://www.funradio.fr/) |
| Virgin Radio Classic Rock | [Virgin Radio Italy](https://www.virginradio.it/) |
| THE LYNX Classic Rock / Super 70s | [The Lynx](https://www.thelynx.net/) |
| Hard Rock Heaven | [Hard Rock Heaven](https://www.hardrock.fm/) |
| ChroniX Radio Metalcore | [ChroniX Aggression](https://www.chronixradio.com/) |
| Studio Brussel | [VRT](https://stubru.be/) |
| 2000 FM RnB & Hip-Hop | [Big R Radio](https://www.bigrradio.com/) |
| RDMIX LOVE SONGS | [RDMIX](https://rdmix.com/) |
| Loca FM Urban | [Loca FM](https://www.locafm.com/) |
| Bassdrive DnB | [Bassdrive](https://bassdrive.com/) |
| Nightwave Plaza | [Nightwave Plaza](https://plaza.one/) |
| Lofi 24/7 | [Lofi 24/7](https://www.lofi247.com/) |
| Ambient Sleeping Pill | [Stereoscenic](https://stereoscenic.com/) |
| 101 SMOOTH JAZZ | [101 Smooth Jazz](https://101smoothjazz.com/) |
| 1.FM Blues | [1.FM](https://www.1.fm/) |
| Your Classical Relax | [MPR / APM](https://www.yourclassical.org/) |
| Los 40 Mexico | [Prisa Radio](https://los40.com.mx/) |
| Latina Reggaeton | [Latina](https://www.latina.fr/) |
| Chocolate FM | [Chocolate FM](https://www.chocolatefm.es/) |
| La Grosse Radio Reggae | [La Grosse Radio](https://www.lagrosseradio.com/) |
| Addictive 50s Golden Oldies | Addictive Radio |
| Nostalgie New York | Nostalgie |
| J1 Gold Oldies | [J1 Radio](https://www.j1radio.com/) |
| Radio Caroline | [Radio Caroline](https://www.radiocaroline.co.uk/) |
| Hits Of Bollywood | [Zeno.FM](https://zeno.fm/) |

Stations discovered via [radio-browser.info](https://www.radio-browser.info/). All streams are freely available for personal listening.

## Credits

- **MVFG** — Frame generation mod providing the HDR overlay bridge, tile-ordered compositing pipeline, shared-memory input forwarding, and double-buffered render surface. GTA6-FM's entire overlay UI is composited through MVFG's present thread
- **[VI-Patch](https://github.com/ZiZc3/VI-Patch)** by ZiZc3 — Radio wheel injection, code caves, vehicle detection, name capture, and game integration architecture. GTA6-FM's game integration is built on VI-Patch's reverse engineering of GTA VI's radio system (PPSA38500 v01.002.001)
- **VI-Patch** — the native station recipe (unhiding a hidden station, the wheel label text, the blank song line),
  the L2 / R2 wheel buttons, the button glyph line, the live label refresh and the icon lookup are after VI-Patch's code and notes
- **lowbit** (viradio, VI-Patch PRs #122 / #174) — the song-in-label idea, radio-wheel-open detection and the live label method
- [dr_libs](https://github.com/mackron/dr_libs) by David Reid — MP3, FLAC, WAV decoding (public domain / MIT-0)
- [stb_vorbis, stb_image, stb_truetype](https://github.com/nothings/stb) by Sean Barrett — OGG Vorbis decoding, image loading, font rendering (public domain)
- [PS5 Payload SDK](https://github.com/john-tornblom/ps5-payload-sdk) by John Tornblom
- PS5 jailbreak & homebrew community

## License

Provided as-is for educational and personal use on jailbroken PS5 consoles.

### Third-Party Licenses

| Library | License | Author |
|---------|---------|--------|
| dr_mp3, dr_flac, dr_wav | Public domain / MIT-0 | David Reid |
| stb_vorbis, stb_image, stb_truetype | Public domain (Unlicense) | Sean Barrett |
| PS5 Payload SDK | ISC | John Tornblom |
