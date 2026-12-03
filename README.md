<p align="center">
  <img src="https://img.shields.io/badge/PS5-Jailbreak-blue?style=for-the-badge&logo=playstation&logoColor=white" alt="PS5 Jailbreak">
  <img src="https://img.shields.io/badge/GTA_VI-Custom_Radio-orange?style=for-the-badge" alt="GTA VI">
  <img src="https://img.shields.io/badge/35+-Stations-green?style=for-the-badge" alt="Stations">
</p>

<h1 align="center">GTA6-FM</h1>

<p align="center">
  <b>Custom internet radio & local music player for GTA VI on jailbroken PS5</b><br>
  <i>Integrates directly with the game's radio wheel as a playable station</i>
</p>

---

## What It Does

GTA6-FM injects a **Custom** station into GTA VI's radio wheel. Tune in to stream live internet radio or play your own music — with the station name right there in the wheel, controller switching, and auto-pause when you step out of a vehicle.

**No game files are modified.** Everything runs in memory and is gone on reboot.

## Features

| | |
|---|---|
| **In-Game Integration** | Adds a "Custom" station to the radio wheel with live station/song names |
| **Internet Radio** | Stream any HTTP radio station (Icecast, Shoutcast, MP3 streams) |
| **Local Music** | Play MP3, FLAC, WAV, OGG from internal storage or USB |
| **Controller Support** | R1 + D-pad Right/Left to switch stations in-game |
| **Smart Pause** | Auto-pauses when you exit vehicles or switch to another station |
| **35+ Stations** | Built-in stations across 16 genres — 90s, Rock, Jazz, Hip Hop, Electronic, and more |
| **Customizable** | Add your own stations via a simple text file |
| **Remote Control** | UDP command interface for external control |

## Quick Start

### Requirements

- PS5 with jailbreak (goldHEN or equivalent)
- ELF loader on port 9021
- GTA VI running
- [PS5 Payload SDK](https://github.com/john-tornblom/ps5-payload-sdk) (for building from source)

### Build & Send

```bash
make SDK=/path/to/PS5_PayloadSDK
make send PS5_IP=<your-ps5-ip>
```

### Play

1. Start GTA VI
2. Send the payload
3. Get in a vehicle and open the radio wheel
4. Select **Custom** — you're live

Switch stations with **R1 + D-pad Right/Left**.

## Custom Stations

Upload your own `stations.txt` to `/data/gta6-fm/` via FTP **before** sending the payload:

```
# One station per line: Name=URL
THE LYNX CLASSIC ROCK=http://rock-lynxradio.radioca.st/stream
90s90s Hits=http://streams.90s90s.de/pop/mp3-192/streams.90s90s.de/
101 SMOOTH JAZZ=http://jking.cdnstream1.com/b22139_128mp3
Bassdrive DnB=http://bassdrive.radioca.st:8702/
```

> **Note:** Only `http://` URLs work. HTTPS is not supported.

Find free stations at [radio-browser.info](https://www.radio-browser.info/).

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

Edit `/data/gta6-fm/radio.txt` (auto-created on first run):

```
mode=car           # car = pause on foot / always = play everywhere
shuffle=1          # 1 = shuffle / 0 = sequential
volume=35          # 0-100
```

## Remote Control

Send UDP to your PS5 on port `9112`:

```bash
echo "next" | nc -u <ps5-ip> 9112
```

| Command | Action |
|---------|--------|
| `next` / `prev` | Switch station |
| `pause` / `resume` | Pause / resume |
| `stop` | Stop player |
| `vol 50` | Set volume |
| `mode car` / `mode always` | Playback mode |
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
└─────────────┘               └──────────────┘              └──────────────┘
```

1. Payload loads, waits for GTA VI
2. Injects "Custom" station into the radio wheel
3. Installs code caves for silent audio + station detection
4. Launches audio service inside SceShellUI (which has speaker access)
5. Streams/decodes audio → resamples to 48 kHz → sends to ShellUI stub
6. Updates radio wheel text with current station/song name

## Project Structure

```
src/
  player/              Radio player core
    radio.c            Main loop, playlist, commands, notifications
    game.c             GTA VI integration (wheel, caves, vehicle, pad)
    decoders.c         MP3/FLAC/WAV/OGG (dr_libs + stb_vorbis)
    stream.c           HTTP streaming, ICY metadata, DNS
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

- **[VI-Patch](https://github.com/ZiZc3/VI-Patch)** by ZiZc3 — Radio wheel injection, code caves, vehicle detection, name capture, and game integration architecture. GTA6-FM's game integration is built on VI-Patch's reverse engineering of GTA VI's radio system (PPSA38500 v01.002.001)
- [dr_libs](https://github.com/mackron/dr_libs) — MP3, FLAC, WAV decoding (David Reid)
- [stb_vorbis](https://github.com/nothings/stb) — OGG Vorbis decoding (Sean Barrett)
- [PS5 Payload SDK](https://github.com/john-tornblom/ps5-payload-sdk) — John Tornblom
- PS5 jailbreak & homebrew community

## License

Provided as-is for educational and personal use on jailbroken PS5 consoles.
