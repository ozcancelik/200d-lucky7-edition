<p align="center">
  <img src="doc/img/banner.svg" alt="200D Lucky7 Edition: 5.7K RAW, MJPEG, digital IS and ALL-I video for the Canon 200D" width="100%">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/camera-200D%20%2F%20SL2%20%2F%20Kiss%20X9-5fd38d" alt="Camera: 200D / SL2 / Kiss X9">
  <img src="https://img.shields.io/badge/firmware-1.0.1%20only-f3c14b" alt="Firmware: 1.0.1 only">
  <img src="https://img.shields.io/badge/license-GPL%20v2-blue" alt="License: GPL v2">
  <a href="https://github.com/sponsors/ozcancelik"><img src="https://img.shields.io/badge/help%20me%20buy%20a-200D-ea4aaa" alt="Help me buy a 200D"></a>
</p>

An unofficial [Magic Lantern](https://www.magiclantern.fm/) build that turns Canon's small 200D into a 5.7K RAW camera,
and plays the clips back in the camera.

**[Download](../../releases)** · [Install](#install) · [Use](#use) · [Build](#build) · [How it works](doc/200D.md) · [Support](#support)

<p align="center">
  <a href="https://www.youtube.com/watch?v=Y3x0GTRPl7w"><img src="https://img.youtube.com/vi/Y3x0GTRPl7w/maxresdefault.jpg" alt="Video: Canon 200D / SL2 shooting 5.7K RAW" width="80%"></a>
  <br>
  <a href="https://www.youtube.com/watch?v=Y3x0GTRPl7w"><b>▶ Watch it on YouTube: Canon 200D / SL2 shooting 5.7K RAW</b></a>
</p>

## Features

Compared with the [Magic Lantern code for the 200D](https://github.com/reticulatedpines/magiclantern_simplified) that this
build is based on:

### New

- **5.7K crop mode:** the full width of the sensor, up to 1920x2422, which becomes 5760x2422 in post. LiveView shows the
  whole frame in the right shape.
- **Lossless RAW** in 14, 12 and 10 bit: smaller files, longer clips
- **Sound in RAW clips:** 48 kHz stereo, inside the MLV file
- **5.7K MJPEG video:** 8 bit 4:2:2 MOV files with sound, for long clips
- **Digital IS:** for MJPEG, and for Canon's own MP4 clips
- **H.264 ALL-I at 90 Mbit/s** for Canon's 1080p MP4 clips (Canon records about 30 Mbit/s), also for HDR movies
- **Player:** gallery with thumbnails for RAW and MJPEG clips, with sound. It uses Canon's hardware decoders and display.
- **Focus peaking,** rewritten for this camera so that it keeps up with the picture
- **Not tested on the camera yet:** zebras, histogram, waveform, vectorscope, false color and spotmeter are switched on for
  the 200D, and the player can use LUTs. Tell me how they work for you.

### Improved

- The RAW aspect ratio you choose is shown in LiveView
- ISO, shutter and aperture of Canon's auto exposure are shown in movie mode
- ML steps aside while you change the exposure, so that Canon's own display stays visible

### Fixed

- 12 and 10 bit RAW lost every other frame
- The ML menu closed by itself in LiveView
- Old text stayed on the screen
- ML drawings did not line up with the LiveView picture

## Video modes

| Mode | In the file | After a 3x stretch | Frame rate |
|---|---|---|---|
| RAW 2420p | 1920x2422 | 5760x2422 | 24, 25 |
| RAW 2160p | 1920x2162 | 5760x2162 | 30 |
| RAW 2000p | 1920x2002 | 5760x2002 | 24, 25 |
| RAW 1080p | 1920x1080 | not needed | 25 (24 and 30 not tested) |
| MJPEG 2420p | 1920x2280, with IS 1728x2048 | 5760x2280, with IS 5184x2048 | 24 (25 not tested) |
| MJPEG 2000p | 1920x1872, with IS 1728x1680 | 5760x1872, with IS 5184x1680 | 24 (25 not tested) |

**How fast must the card be?** With about **80 MB/s** you can record 5.7K RAW at 24 fps continuously, in 12 bit lossless.
To get there, use a fast card and SD overclocking: module `sd_clock`, *SD speed autotune*. A slower card gives shorter clips,
10 bit or a lower RAW aspect ratio needs less. Overclock at your own risk: some cards do not tolerate it, and clips can be lost.

MJPEG needs only about 5 to 7 MB/s, so slow cards can record it too. It stops by itself after about 8 minutes or at 4 GB.

## Install

> [!WARNING]
> This is experimental and was tested on one camera. You use it at your own risk. If the camera freezes, take the
> battery out and put it back in.

You need a 200D with firmware **1.0.1**. It is not for the 200D Mark II.

**Is Magic Lantern new on your camera?** First install the official build and check that it starts:
[Magic Lantern for the 200D](https://builds.magiclantern.fm/200D.html). It prepares the camera and the card. This package
does not do that.

Then, with the card in your computer:

1. Delete the folders `ML/modules` and `ML/SETTINGS` on the card. Modules of another version can keep all modules from
   loading. Your clips are in `DCIM`, they stay.
2. Download the zip from [Releases](../../releases) and unpack it to the top of the card. Merge the `ML` folder, replace
   `autoexec.bin`.
3. In the camera, open the ML menu > *Modules* and switch on `crop200d`, `mlv_lite`, `mlv_play` and `file_man`. Turn the
   camera off and on.

## Use

1. In Canon's menu, choose 1920x1080 at 24, 25 or 30 fps.
2. *Movie > Crop mode > Preset* chooses the 5.7K mode.
3. *Movie > RAW video*, or *Crop mode > MJPEG video*, chooses what the REC button records.
4. PLAY in LiveView opens the gallery while RAW video or MJPEG video is on. The wheel goes to the next clip.

**In post:** stretch 5.7K RAW clips 3x horizontally. MJPEG clips carry that setting, most players do it for you.

**Playback speed:** MJPEG clips play in the camera at normal speed, in sync with the sound. The largest MJPEG modes skip a few
frames on the camera screen to keep up (about 20 of 24 per second); the file itself has every frame. The first playback of a
RAW clip is slow, since it builds a small `.PRX` file for the next ones.

## Known problems

- RAW: do not turn LiveView off during a clip, the camera can stop with an error.
- MJPEG does not work at 30 fps yet.
- Digital IS lags on fast pans, and can drift a little in the dark on a tripod.
- The screen flickers for a moment when the crop mode changes.
- Not tested: HDMI output with crop mode.

Found something else? Open an [issue](../../issues) with the mode, the frame rate and what you pressed. Please do not
report problems of this build to the Magic Lantern team.

## Support

**I do not own a 200D.** If this build is useful to you, you can help me buy one, so that I can keep testing and improving
it: **[github.com/sponsors/ozcancelik](https://github.com/sponsors/ozcancelik)**

Test reports help too: other cards, lenses and longer clips.

## Build

On macOS, with `arm-none-eabi-gcc` from Homebrew:

    ./build.sh

The result is `out/magiclantern.zip`. `tools/200d/copy_to_card.sh` updates a card that already has this edition and
compares every file.

| Folder | Content |
|---|---|
| `platform/200D.101/` | camera addresses and settings |
| `modules/` | crop mode and MJPEG (`crop200d`), RAW video (`raw_video/mlv_lite`), player (`raw_video/mlv_play`), and others |
| `src/`, `tcc/`, `build_tools/`, `data/` | shared Magic Lantern code and files |
| `tools/200d/` | tests that run on a computer, copying to the card |

Only what the 200D needs is in here. The technical notes, with addresses, are in [doc/200D.md](doc/200D.md).

## Credits

- The **Magic Lantern team**, for everything this is built on:
  [magiclantern_simplified](https://github.com/reticulatedpines/magiclantern_simplified) (dev branch, commit `142472e95`)
  and its 200D port.
- **g3gg0, a1ex and ayshih**, authors of the original MLV player. The gallery version comes from
  [Crop Mor3](https://github.com/ozcancelik/crop_mor3).
- **Özcan Çelik**, 200D Lucky7 Edition.

License: GPL v2, see [COPYING](COPYING). This project is not affiliated with Canon or the Magic Lantern team.

**Use of AI.** Most of the 200D code added here was written with an LLM (Claude) and tested on a camera by the author. The
Magic Lantern team does not accept larger contributions of this kind, see their
[LLM policy](https://github.com/reticulatedpines/magiclantern_simplified/blob/dev/LLM_POLICY.md).
