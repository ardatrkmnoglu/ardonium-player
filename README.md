# Ardonium Audio Player

An audio player for Linux, written in C. You can change the speed and pitch of a
song independently, add reverb, and play songs back to back without a gap or with
a crossfade.

**TODO:**
- a GNOME interface with a sound panel
- playlists and a music library
- DJ-style mixing between any two songs

## Build

On Ubuntu 26.04:

```sh
sudo apt install build-essential meson pkg-config \
  libavformat-dev libavcodec-dev libavutil-dev libswresample-dev \
  librubberband-dev libpipewire-0.3-dev \
  libglib2.0-dev

meson setup build
ninja -C build
```

Without `libglib2.0-dev` the player still builds, but media keys and `playerctl`
won't work.

## Install

```sh
./user-install.sh    # only for the current user
./install.sh         # for all users, asks for your password
./update.sh          # get the newest version from GitHub and install
./uninstall.sh       # remove the player
```
## Usage

```sh
ardonium-player song.mp3
ardonium-player -s 0.85 -t -r 0.4 song.mp3        # slowed + reverb
ardonium-player -s 0.85 -p -1.8 -r 0.2 song.mp3   # independent speed and pitch setting
ardonium-player -x 6 one.flac two.flac            # 6 second crossfade
```
*In build + no installation case, use `./build/ardonium-player` inside the root of the repository.*

| Option | Meaning |
| --- | --- |
| `-s N` | speed, 1 = as recorded |
| `-p N` | pitch in semitones |
| `-t` | pitch follows speed, like slowing down a record |
| `-r N` | reverb, 0 to 1 |
| `-d N` | reverb time in seconds |
| `-x N` | crossfade in seconds |

| Key | Action |
| --- | --- |
| `Space` | pause |
| `h` / `l` | previous / next song |
| `j` / `k` | seek 5 seconds back / forward |
| `s` / `S` | slower / faster |
| `p` / `P` | pitch down / up |
| `r` / `R` | less / more reverb |
| `t` | link pitch to speed |
| `q` | quit |
| `1-2-3-...-9-0` | navigate through the song |

The player appears in the GNOME media controls, reacts to media keys and works with
`playerctl`:

```sh
playerctl -p ardonium-player play-pause
```

## How it works

```
file -> decoder -> speed and pitch -> reverb -> mixer -> limiter -> PipeWire
        FFmpeg     Rubber Band
```

Each song runs on its own deck, so two songs can overlap with different settings.
The engine lives in `src/engine` and doesn't depend on any GUI toolkit;
`src/engine/engine.h` is the place to start reading.

## Tests

```sh
meson test -C build
```

The tests measure pitch, tempo, reverb decay, song transitions and seeking, and check
the queue and the media controls. The file format test needs the `ffmpeg` program and
is skipped without it.

## Acknowledgement

The audio engine (mostly), tests, and build files are built with the help of Claude.
The rest: the whole audio player CLI (`ardonium-player`), queue and a part of the audio engine is my own work.
I will also build the stuff in TODO part on my own.

## License

GPL-3.0-or-later

