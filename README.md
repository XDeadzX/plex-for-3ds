# Plex 3DS

A native Plex client for the Nintendo 3DS. Sign in with a plex.tv link code, pick one of your Plex servers, browse your movie and TV libraries, and watch them on the top screen. Your Plex server transcodes each video to a small H.264 stream (144p to 480p) so the 3DS can play it.

Status:

- **Verified on real New 3DS hardware**, using its hardware H.264 decoder. Local and remote streaming both work (tested at 360p, 1000 kbps).
- **Not yet run on original (Old) 3DS hardware.**
- **Verified working in the Azahar emulator without the New 3DS video decoder.** When the hardware decoder isn't available, the app falls back to software decoding and still plays, so the Old 3DS path should work, but it hasn't been confirmed on a real console.

Based on [jellyfin-3ds](https://github.com/bogocat/jellyfin-3ds) (GPLv3). The video pipeline (FFmpeg demux, MVD hardware H.264 decode, NDSP audio, A/V sync) comes from that project. The Plex sign-in, server picker, API client and UI are new.

Also inspired by [3d-jelly](https://github.com/8-bitStudio/3d-jelly), another Jellyfin client for the 3DS.

## Requirements

- **New 3DS / New 2DS XL** recommended (hardware H.264 decoder, up to 480p). On consoles without it, video falls back to software decoding, capped at 240p. That path works in Azahar but is untested on a real original 3DS.
- Custom firmware ([Luma3DS](https://github.com/LumaTeam/Luma3DS)) and the Homebrew Launcher.
- A Plex Media Server that is allowed to transcode video (on by default).

## Install

1. Copy `plex-3ds.3dsx` to `sdmc:/3ds/plex-3ds/plex-3ds.3dsx`.
2. Launch it from the Homebrew Launcher.

## First launch

1. The top screen shows a 4-character code. On your phone or computer, open **plex.tv/link**, sign in, and type the code.
2. The 3DS picks up the sign-in by itself within a few seconds.
3. Choose your server. The app tries the server's LAN address first (plain HTTP, quickest on the 3DS), then its secure plex.direct address, then Plex Relay.
4. Your sign-in and server are saved to `sdmc:/3ds/plex-3ds/config.ini`, so later launches go straight to your libraries.

## Controls

| Screen | Button | Action |
|---|---|---|
| Lists | D-pad Up/Down | Move |
| Lists | D-pad Left/Right | Jump 5 rows |
| Lists | A (or tap twice) | Open / play (resumes where you left off) |
| Lists | Y | Play from the beginning |
| Lists | B | Back |
| Lists | L / R | Previous / next page (libraries with more than 50 items) |
| Lists | SELECT | Search |
| Lists | X | Settings |
| Player | A | Pause / resume |
| Player | L / R | Back / forward 30 seconds |
| Player | ZL / ZR | Back / forward 5 minutes |
| Player | B or X | Stop |
| Player | D-pad Down / Up | Turn the bottom screen (and its backlight) off / on |
| Servers | Y | Refresh, SELECT signs out |
| Anywhere | START | Exit |

Settings: quality (144p / 240p / 360p / 480p experimental), video bitrate (300 to 2000 kbps), audio bitrate, burned-in subtitles, auto-play next episode, change server, sign out.

## Building

Needs Docker, or devkitPro with `3ds-dev 3ds-curl 3ds-mbedtls 3ds-zlib`.

```bash
./build.sh          # first run cross-compiles FFmpeg (~15 min), then builds plex-3ds.3dsx
```

Or by hand inside the `devkitpro/devkitarm` image:

```bash
bash lib/ffmpeg/build-ffmpeg.sh   # once; adds mpegts, mov and matroska demuxers
make
```

## How playback works

```
Plex server                                   New 3DS
/video/:/transcode/universal/start.m3u8 ─HLS─► curl thread (segments) ─► ring buffer
  H.264 Baseline L3.1, 400x240                 ─► FFmpeg MPEG-TS demux
  AAC stereo, MPEG-TS                          ─► MVD hardware H.264 ─► top screen
                                               ─► FFmpeg AAC ─► NDSP audio
```

The app asks Plex for a transcode decision first, then opens the HLS stream and appends its MPEG-TS segments, in order, to the player's buffer. It tries up to four request variants until the server accepts one (`full` with a custom client profile capping H.264 at level 3.1 and 400x240, then `web`, `plexapi` and `bare`, each with fewer parameters). The first one that works is remembered until the app closes. (v0.1.2 used progressive `protocol=http`, which servers rejected with HTTP 400.) Seeking starts a new transcode at the new offset and stops the old one. Progress is reported to `/:/timeline` every 10 seconds, so resume points and the "Now Playing" dashboard work.

## Known unknowns (check these on first test)

These parts are educated guesses that could not be checked without a real server:

1. **Which request variant works.** The debug log (`sdmc:/3ds/plex-3ds/debug.log`) shows `PLEX: mode ... -> accepted/rejected` for each try. Tokens are masked in the log, so it is safe to share.
2. **H.264 profile.** If Plex sends Main/High profile with B-frames, the MVD decoder may show corrupt frames. The profile limitation in `build_profile_extra()` in `src/api/plex.c` is the knob.
3. **Start offset timestamps.** Position after seeking is measured from the first timestamp in the stream, so it should be right whether or not Plex keeps the original timestamps.
4. **plex.tv over TLS.** Certificate checks are off (the 3DS has no CA store), same as the Jellyfin client. A bundled CA file is on the roadmap.

On the Plex server, Settings > Troubleshooting > Logs shows the transcoder's view of each request.

## Roadmap

- [x] Test on New 3DS hardware against a real server
- [ ] Test on original (Old) 3DS hardware (software decoding path, 144p to 240p)
- [ ] Audio track selection
- [ ] Music libraries
- [ ] Bundled CA certificates
- [ ] CIA build

## License

GPLv3, inherited from jellyfin-3ds. See `LICENSE`.
