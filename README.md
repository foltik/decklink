> [!CAUTION]
> This repo was entirely AI generated.
> It is not representative of my taste or style, and only exists as a reference for other AIs.
> If you're a human, please have a look at my other human written repos.

<br><br><br><br><br><br><br><br><br><br><br><br><br><br><br><br><br><br><br><br>

# decklink: Blackmagic DeckLink Quad HDMI Recorder driver

Open-source Linux driver for the DeckLink Quad HDMI Recorder (PCI bdbd:a14e)
only. Four V4L2 capture nodes and one ALSA card with one capture PCM per
HDMI input. Register map and DMA format: see HARDWARE.md.

## Build and load

    make
    sudo modprobe -a videodev videobuf2-v4l2 videobuf2-dma-sg v4l2-dv-timings snd-pcm
    sudo insmod decklink.ko

`make` builds against the running kernel; pass `KDIR=` for another build
tree. With Nix, `nix develop -c sh -c 'make KDIR=$KDIR'` uses the kernel of
the nixpkgs revision pinned in flake.nix (6.18.15); pin the revision your
system runs.

## Install (NixOS)

package.nix builds the module for whatever kernel the system uses. In
configuration.nix:

    boot.extraModulePackages = [
      (config.boot.kernelPackages.callPackage /path/to/decklink/package.nix { })
    ];

The module is loaded automatically for PCI bdbd:a14e from the next boot on.

## Use

    v4l2-ctl -d /dev/video2 --query-dv-timings
    v4l2-ctl -d /dev/video2 --set-dv-bt-timings query
    ffmpeg -f v4l2 -i /dev/video2 -f alsa -i hw:decklink,2 out.mkv
    gst-launch-1.0 v4l2src device=/dev/video2 ! ... alsasrc device=hw:decklink,2 ! ...

/dev/videoN and PCM device N are input N+1 (connector order).

## Status

| Milestone | State |
|-----------|-------|
| 1 bring-up, signal status | done |
| 2 single input capture | done: 2160p60 UYVY and 1080p60 RGB, no drops, no tearing on a full-screen flash test |
| 3 four inputs, DMABUF, source change | done: two live inputs concurrently, DMABUF import/export, events |
| 4 ALSA with A/V sync | done: stereo test tone from a Mac captured at the right level and frequency, no dropped samples in 45 s; flash-and-beep clip from the same Mac: audio 2 to 21 ms after the frame timestamp |
| 5 v4l2-compliance -s, ffmpeg, GStreamer | all pass, no warnings (DMABUF with --expbuf-device); ffmpeg v4l2+alsa; v4l2src/alsasrc |

## Limitations

- The card does no RGB/YCbCr conversion. Formats offered follow the source:
  UYVY for YCbCr sources, XBGR32/XRGB32 for RGB sources. S_DV_TIMINGS with
  the queried timings latches the source's family.
- 10-bit is not implemented yet. The card's R10l RGB packing looks like
  V4L2_PIX_FMT_RGBX1010102 (unverified); its v210 YCbCr packing has no V4L2
  fourcc and would need one added. HDR metadata (PQ/BT.2020, HDR10 controls)
  is available from the card but not wired up.
- Only progressive 720p, 1080p, 2160p and 4096x2160 CEA modes are exposed.
  Interlaced, SD and PC modes exist in the hardware mode table but are untested.
- No signal-change interrupt was found; the signal is sampled on the card's
  free-running 50 Hz interrupt and a change raises V4L2_EVENT_SOURCE_CHANGE.
- The card has no visible +5 V detect. V4L2_CID_DV_RX_POWER_PRESENT reports
  the HDMI link-active bit instead (updated from the 50 Hz interrupt, with
  control events), so a sleeping source that keeps 5 V reads as not present.
- Audio is 48 kHz only, 24 significant bits (S32_LE, or S16_LE truncated),
  2 to 16 channels. Only stereo was tested (left and right land on channels
  1 and 2); the layout of multichannel HDMI audio is unverified. The card has
  no usable "audio present" status, so a source that sends no audio reads as
  digital silence.
- Video buffers are timestamped (CLOCK_MONOTONIC, end of frame) in the frame
  interrupt; audio positions are advanced in every interrupt of the same input.
- G_EDID briefly takes the card's EDID window; S_EDID holds it 100 ms, which
  makes the source re-read the EDID (a hot-plug pulse).

## Tools

tools/cap.sh and tools/settim.sh wrap v4l2-ctl; tools/peek.py reads BAR0
read-only while no driver owns it; tools/wavstat.py prints per-channel levels;
tools/tonecheck.py checks a recorded sine for level, frequency and dropped
samples; tools/framediff.py compares raw frames of a static picture.
