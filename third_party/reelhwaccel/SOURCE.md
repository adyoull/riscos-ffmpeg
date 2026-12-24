# riscos-reelhwaccel devkit (vcdec and vcenc: H.264 on the Raspberry Pi's VideoCore; hevcdec)

`build/build-ffmpeg.sh` builds FFmpeg with `--enable-vchiq` (patch 0021,
`h264_vchiq`) when `include/vcdec.h` and `lib/libvcdec.a` are here, and
without it otherwise. `build/build-apps.sh` then links Reel, ReelEGL and
the EGL examples with `-lvcdec`, and the devkit carries `libvcdec.a`.

- From https://github.com/adyoull/riscos-reelhwaccel's devkit (GPL version
  2, the same licence as Linux's vchiq-mmal driver: none of the driver's
  code, but treated as derived from it, having used it as its reference;
  a new implementation over RISC OS's VCHIQ module
  with its own MMAL client, based on the MMAL message formats as that
  driver's headers define them): `include/vcdec.h`,
  `lib/libvcdec.a`, `COPYING`, `README.md`. `Licence` is ours, packaged
  as docs.Licences.ReelHWAccel.
  Patch 0021 is the devkit's `ffmpeg/0001-avcodec-h264_vchiq.patch`.
- Devkit 0.2.59, `riscos-reelhwaccel-devkit-0.2.59.tgz` (sha256
  b703c58bf335c7d03cce9be9d4081468e10b8f75e71b591859d2cb0bdf80f258, dist/r113):
  hwvideo 0.19: when the VPU of a program that has gone is taken over, that
  program's buffers (29 MB) are freed too. Patches, interface and HWVideoIPU
  0.03 as in 0.2.58.
- Devkit 0.2.58, `riscos-reelhwaccel-devkit-0.2.58.tgz` (sha256
  32887f999b371114dc5e0fd72614209733e71b2266c6699a9626e3784619666b, dist/r111):
  hwvideo 0.18 and HWVideoIPU 0.03: the ARMX6's VPU starts its next picture
  from its own interrupt, if it has the packet (reelcore's vpu_feed); a VPU
  left running by a program that has gone is taken over; a decoder closed on
  a worker core no longer logs to a handle that may have been freed. Patch
  0033 has the devkit's 0004 (a waiting packet taken at each call); 0021 and
  0027 are the same as before, and 0023 as below. `hevcdec_keep_buffers` isn't used.
- Devkit 0.2.57, `riscos-reelhwaccel-devkit-0.2.57.tgz` (sha256
  04374f4aa4458de26e0d59a6aaf87be173661ecc3545c57db67785883ecf97ea, dist/r110),
  in riscos26 and Reel 0.1.33: hwvideo 0.17: a stream whose picture size goes up part way no longer has
  the ARMX6's VPU write past its picture buffers (every devkit before it
  does: don't go back); the VPU decodes the next picture while one is
  shown (0.2.56); 4K HEVC halved quicker (hevcdec 0.1.23), vcdec 0.4.20
  (0.2.55). Patches 0021, 0027 and 0033 have the devkit's 0001, 0003 and
  0004: a keyframe joined to its parameter sets once, not again at each
  retry; a packet looked through only to its first slice; sched_yield
  while nothing moves. 0023 is unchanged (the devkit's 0002 has a
  `clear_frames` option we don't take). HWVideoIPU 0.02 unchanged.
- Devkit 0.2.52, `riscos-reelhwaccel-devkit-0.2.52.tgz` (sha256
  14b959d78eb670f01ed8af9984ff60f05e346f1801176866565ecaf65bc5b21e, dist/r104,
  release v0.2.52): hwvideo 0.13, `hwvideo_frame_show` (a picture shown on the
  screen the best way the machine has: the GPU through RISC3D's YUV present,
  else IPU2, else the ARM), which reelcore_draw_hw_start now uses in place of
  `hwvideo_frame_to_rgb_start`. No structure changed shape; the libraries
  rebuilt; the patches (0033 the same as 0.2.51's) and HWVideoIPU unchanged.
- Devkit 0.2.51, `riscos-reelhwaccel-devkit-0.2.51.tgz` (sha256
  fc44ee797253660a8da70e30a97a5d83cb586f17a9c7a05aead6dc5505bb6953, dist/r101):
  hwvideo 0.12 (`hwvideo_frame_find` finds the VideoCore's frames too);
  h264_reelhw (patch 0033, the devkit's `ffmpeg/0004-avcodec-h264_reelhw.patch`)
  gained `nv12`, 0 by default: NV12 frames where the decoder gives them (the
  VideoCore), yuv420p elsewhere. vcdec 0.4.18, hevcdec 0.1.22, the other
  patches and HWVideoIPU unchanged. Reel doesn't ask for NV12 yet.
- Devkit 0.2.50, `riscos-reelhwaccel-devkit-0.2.50.tgz` (sha256
  9b22541d8131b7d75b9afd9da5276449328a1253c3c7a203a3f4a75b28c7869c, dist/r100):
  hwvideo 0.11 (`HWVIDEO_LAYOUT_NV12` on request on the VideoCore;
  `hwvideo_frame_buffer` for the Pi's vcdec and hevcdec frames too, with
  their layout and window: `hwvideo_buffer` and `hwvideo_config` grew),
  vcdec 0.4.18 (the port set again when a format change's crop differs:
  a decoder opened at a rounded size, 1920x1088, got no pictures),
  hevcdec 0.1.22. The patches and HWVideoIPU unchanged. reelcore takes
  only I420 buffers for a GPU (`reelcore_hw_yuv`).
- Devkit 0.2.48, `riscos-reelhwaccel-devkit-0.2.48.tgz` (sha256
  ab0f04e2d57d8f687d42c1c00c72b59773fc023d2bdca2fd5c80382f03c461d3, dist/r96,
  release v0.2.48): hwvideo 0.10, vcdec 0.4.16,
  vcenc 0.1.10, hevcdec 0.1.21. The decoders are core 0's, said and checked:
  with MWC, a call that would touch the hardware from a worker core is
  refused (EINVAL, "called on an MWC worker core") instead of faulting, and
  frames released or decoders closed there are given back at the next call
  on core 0 (MWC_CurrentCore, one SWI a call; nothing without MWC). The API,
  ABI and patches (0021, 0023, 0027, 0033) unchanged; HWVideoIPU 0.02.
- Devkit 0.2.47, `riscos-reelhwaccel-devkit-0.2.47.tgz` (sha256
  5a8f11964eb62218263fbd72462e7ce041c7f2b3945d6d3373abf9ec5780189b, dist/r93),
  release v0.2.47: hwvideo 0.9, `hwvideo_frame_buffer` (a coda
  frame's whole picture buffer, for EGLImages over the decoder's pictures;
  not used yet), additive over 0.8; the libraries rebuilt; HWVideoIPU 0.02
  and patch 0033 unchanged.
- Devkit 0.2.46, `riscos-reelhwaccel-devkit-0.2.46.tgz` (sha256
  58c5a1ed7df56b02fc3dcbdf1875ef6f2184c34cd223b75ae7be6386b54f5a7f, dist/r92):
  HWVideoIPU 0.02, with ROOL's allocations (the module name and *command
  HWVideoIPU, the error block &824450); hwvideo 0.8 as in 0.2.45 (the
  libraries rebuilt). Patch 0033 unchanged.
- Devkit 0.2.45, `riscos-reelhwaccel-devkit-0.2.45.tgz` (sha256
  d1d96eb9556e4a74494284f36d6bd22776b4fb0065e265d97585c9c4b18ec393, dist/r91):
  hwvideo 0.8 (hwvideo_rgb_pollword) and the HWVideoIPU module
  (`modules/HWVideoIPU,ffa`, the ARMX6: IPU2's interrupt starts each tile
  and sets a poll word when a conversion ends), shipped in !Reel and loaded
  by its !Run. (Its name, command and errors were then provisional:
  allocated for 0.2.46.) Patch 0033 unchanged.
- Devkit 0.2.44, `riscos-reelhwaccel-devkit-0.2.44.tgz` (sha256
  f2ab96fa7b4009630a504f53fca99eb9350df686b2d311275068117713b10145, dist/r90):
  hwvideo 0.7.1. hwvideo_send/receive (and the VPU's waits) start IPU2's
  next tile when one is due, so a conversion moves on while the program
  waits in the decoder. Patch 0033 unchanged.
- Devkit 0.2.43, `riscos-reelhwaccel-devkit-0.2.43.tgz` (sha256
  357a9c352d9a3d06c0b349cc6f4f66122f84ddb0ed611ce2b38813b705ae228d, dist/r89):
  hwvideo 0.7, which includes 0.2.42's 0.6.1. On the ARMX6, coda's frames
  converted to 32bpp and scaled by the i.MX6's IPU2
  (hwvideo_frame_to_rgb_start/hwvideo_rgb_poll, HWVIDEO_FEAT_RGB). Under
  RISC OS on Linux, a v4l2 backend (bcm2835-codec on a Pi). Patch 0033 is
  its regenerated 0004 (h264_reelhw's backend option takes "v4l2").
- Devkit 0.2.41, `riscos-reelhwaccel-devkit-0.2.41.tgz` (sha256
  0194d555355013815d498bb57366c99b4146a6fd22f1f0577660441947bcf819, dist/r87):
  hwvideo 0.5.2. On the ARMX6 a VPU run that decoded nothing held the
  decoder only while more stream could still be sent: with coda's queue
  full (64 packets) it no longer deadlocks ("No picture from coda in 5 s",
  then the ARM, as ReelEGL did). Patch 0033 unchanged.
- Devkit 0.2.40, `riscos-reelhwaccel-devkit-0.2.40.tgz` (sha256
  c9ad9c9a09e5c41e0dae32cb0ad45f9f959cb73e27f40e0a63e0adb8ebe43bdd, dist/r86):
  hwvideo 0.5.1. On the ARMX6 the VPU is told of every packet sent during
  a run (a run short of stream no longer "stops answering" after a
  second), and a skipped picture is judged by the skip setting its run
  started with (pictures no longer carry a neighbour's pts when
  skip_frame is toggled). Patch 0033 unchanged.
- Devkit 0.2.39, `riscos-reelhwaccel-devkit-0.2.39.tgz` (sha256
  da6cfda8b00b638fdc64ba79dc187c3be1f6f70e395620621fc66dd025d2187b, dist/r85):
  h264_reelhw honours skip_frame on the ARMX6's VPU (NONREF: non-reference
  pictures passed over undecoded; NONINTRA and above: all but I pictures);
  vcdec decodes every picture as before. Patch 0033 is its new 0004.
- Devkit 0.2.38, `riscos-reelhwaccel-devkit-0.2.38.tgz` (sha256
  ff3e2e2d40cf427bc3caefb3addbff649c34445c6a79616f0d90ea745fbcd49d, dist/r84):
  hwvideo 0.4.2. On the ARMX6, once a picture has been dropped as late
  (drop_before), a receive waits for the runs under way (at most 20 cs a
  call) until one is on time: with 0.4.1 a player calling once a picture
  never caught up, and no picture came out. Patch 0033 unchanged.
- Devkit 0.2.37, `riscos-reelhwaccel-devkit-0.2.37.tgz` (sha256
  b25ce9b7772a43eb32b5342b82aeadfad108c2385f2fefdacf35ac7a7e364185, from
  the devkit's dist/r83, before its GitHub release; includes 0.2.35 and
  0.2.36): hwvideo 0.4.1. On the ARMX6 (coda) the VPU decodes the next
  picture while the program works (receive starts it and returns
  EAGAIN, 0.2.35); the VPU and its frames are kept between decoders, so a
  second file or a seek starts in under half a second rather than nearly
  five (0.2.36; `ReelHWAccel$CODAKeep` 0 for the old way), and a close
  logs where the VPU's time went; with `ReelHWAccel$CODAFirmware` unset,
  `Choices:ReelHWAccel.vpu_fw_imx6q` (!VPUFirmware's) is used, path
  variables allowed, and never on a Pi or RISC OS on Linux (0.2.37). Patch
  0033 (its 0004) and the others unchanged; the Pi unchanged.
- Devkit 0.2.34, `riscos-reelhwaccel-devkit-0.2.34.tgz` (sha256
  512637ad10e80697c5c55887cb6ab703db0a85ff9e911ea8b3a072b1121db8df, from
  the devkit's dist/r80, before its GitHub release; includes 0.2.32 and
  0.2.33): hwvideo 0.2 (`include/hwvideo.h`, `lib/libhwvideo.a`), one
  interface over the hardware decoders, using the one the machine has:
  the VideoCore (vcdec) on a Pi, the i.MX6's VPU (coda) on an ARMX6 when
  `ReelHWAccel$CODAFirmware` names NXP's firmware. Patch 0033 is the
  devkit's `ffmpeg/0004-avcodec-h264_reelhw.patch` (`h264_reelhw`;
  `build-ffmpeg.sh` configures `--enable-reelhw` when hwvideo is here).
  hevcdec 0.1.20 (0.2.32: `no_clear_frames`, not used by patch 0023,
  which is unchanged, as are 0021 and 0027).
- Devkit 0.2.31, `riscos-reelhwaccel-devkit-0.2.31.tgz` (sha256
  702e5440c9191c3381d92b76b10b3344885ea90e0793c7006687b94540b31184, from
  the devkit's dist/r71, before its GitHub release; includes 0.2.30):
  vcdec 0.4.15 no longer asks the decoder to stop at an aspect or colour
  change (0.4.12-0.4.14 did, as Linux's driver, but never set the port up
  again, so an H.264 stream whose SPS gives its colours gave no picture
  after the format change: Reel on the Pi, h264_1080p30). 0.2.30: no
  import above the VideoCore's first 1 GB, logged where imports are, a
  DSB before each buffer is handed over (vcdec 0.4.14, vcenc 0.1.9).
  hevcdec as in 0.2.29. Patches 0021, 0023 and 0027 unchanged.
- Devkit 0.2.29, `riscos-reelhwaccel-devkit-0.2.29.tgz` (sha256
  42208dc121b9ac14ad3cb5f89cf9899217468445d720055c52622807ea90ebd2, from
  the devkit's dist/r69, before its GitHub release): vcdec 0.4.13 and
  vcenc 0.1.8 read the program's shared memory service (SMEM) whenever an
  MMAL read finds nothing, so a message the VideoCore sends on it unasked
  no longer sits unread (a candidate for the decoder and encoder going
  quiet together), and count what came (`smem_unasked`, `smem_stale`).
  hevcdec as in 0.2.28. Patch 0027 takes the devkit's 0003 change (the
  encoder's state line in 512 bytes); 0021 and 0023 unchanged. Patch 0032
  (ours) logs the decoder's stats, SMEM's among them, when no picture
  comes for 5 s.
- Devkit 0.2.28, `riscos-reelhwaccel-devkit-0.2.28.tgz` (sha256
  58c7780aad0ffa9cdce2bc8500f9d528b4b47977ae85eb5c57037c90a5654659, from
  the devkit's dist/r66, before its GitHub release): hevc_hwdec's
  `prealloc_frames` (frames made as hevcdec opens). hevcdec 0.1.19,
  vcdec 0.4.12, vcenc 0.1.7 and the headers as in 0.2.27 (the libraries
  rebuilt). Patch 0023 is the devkit's new
  `ffmpeg/0002-avcodec-hevc_hwdec.patch`; 0021 and 0027 unchanged.
- Devkit 0.2.27, `riscos-reelhwaccel-devkit-0.2.27.tgz` (sha256
  a0b26c542961efbaa8f17862a7d9beb898c7abc2efa1057bf94e7e9b7a51da65, from
  the devkit's dist/r65, before its GitHub release): hevcdec 0.1.19
  (`hevcdec_stats.phys_low`/`phys_high`, at the end), vcdec 0.4.12 and
  vcenc 0.1.7 as before (libvcdec.a rebuilt). hevc_hwdec's
  `spare_frames` defaults to 8 rather than 2, so ffmpeg, ffplay and
  Strada no longer give a frame back and claim it again for almost every
  picture (Reel passes its own). Patch 0023 is the devkit's new
  `ffmpeg/0002-avcodec-hevc_hwdec.patch`; 0021 and 0027 unchanged; the
  header, README and libraries replaced.
- Devkit 0.2.26, `riscos-reelhwaccel-devkit-0.2.26.tgz` (sha256
  8d1c285721edac7b2bb257ffae0bcfad6e62f1b31f28e6dba6898a2419c4d731, from
  the devkit's dist/r64, before its GitHub release; includes 0.2.25):
  hevcdec 0.1.18, vcdec 0.4.12, vcenc 0.1.7. hevcdec_frame_prepare and
  the _only conversions (a prepared frame converted on any thread, with
  no SWIs and nothing of the decoder's; the cache cleaned by address at
  prepare, so the clean reaches every core); 0.2.25: zero copy for
  h264_encvchiq both ways and for h264_vchiq's input, timestamps kept,
  HEVC's slices to Linux's rpivid in one request (ROL). The patches
  0001-0003 are as in 0.2.24, so 0021, 0023 and 0027 are unchanged; the
  headers (new fields at the ends of the stats and of hevcdec_config)
  and the libraries replaced.
- Devkit 0.2.24, `riscos-reelhwaccel-devkit-0.2.24.tgz` (sha256
  0f736b14dc8f3f02cd7ab128a718aa1200656e3a2e98715939e4cf8ed0b58fa7, from
  the devkit's dist/r61, before its GitHub release): vcenc 0.1.6 (vcdec
  0.4.11 and hevcdec 0.1.16 as before). `vcenc_state` (a line on the
  encoder's buffers and transfers, logged by `h264_encvchiq` when it
  stops), `VCENC_LOG_MESSAGES`, `vcenc_stats.keys_asked`, and a close
  after a stall that leaves the output buffers to the VideoCore. Patch
  0027 is the devkit's new `ffmpeg/0003-avcodec-h264_encvchiq.patch`
  (the new `vchiqenc.c`; the configure, Makefile and allcodecs hunks as
  before, against 0023); 0021 and 0023 unchanged; `vcenc.h` and the
  libraries replaced.
- Devkit 0.2.23, `riscos-reelhwaccel-devkit-0.2.23.tgz` (sha256
  df70da47671d4986ce64bbcc4576d3b3a188c6232f0b8880df558326b115962a, from
  the devkit's dist/r58, before its GitHub release; includes 0.2.22):
  hevcdec 0.1.16 (vcdec 0.4.11 and vcenc as before). On RISC OS on Linux
  hevcdec drives Linux's own rpivid driver (the block is Linux's there),
  with cacheable frames from ROL's kernel 6.6.78-18; native RISC OS is
  unchanged. The patches 0001-0003 are as in 0.2.21, so 0021, 0023 and
  0027 are unchanged; hwhevcdec.h (hevcdec_stats has `backend`,
  hevcdec_frame_export) and the libraries replaced.
- Devkit 0.2.21, `riscos-reelhwaccel-devkit-0.2.21.tgz` (sha256
  9a5fcb89856056f20f0bc509cdcf4c41b0ff6d12884338a7a0168e3651bedf52, from
  the devkit's dist/r55, before its GitHub release; includes 0.2.19 and
  0.2.20): vcdec 0.4.11 (vcenc 0.1.5 and hevcdec 0.1.14 as before). The
  decoder gets its output buffers as soon as it's created (no 2 s wait for
  a first format change); with direct output a seek makes a new VideoCore
  decoder (a flush couldn't stop a picture already started arriving after
  it); a close whose step gets no reply in 300 cs tries nothing more (3 s
  rather than 9). The patches 0001-0003 are as in 0.2.18, so 0021, 0023
  and 0027 are unchanged; vcdec.h (vcdec_stats is bigger: `efch_cs`,
  `first_cs`, `efch_aus`, `efch_waits`) and the libraries replaced.
- Devkit 0.2.18, `riscos-reelhwaccel-devkit-0.2.18.tgz` (sha256
  33c65937382b9d92cdfa80d1416025c68a42f2a1f11955cfa5121ef4bb8c09e1, the
  release v0.2.18): vcdec 0.4.7 (vcenc 0.1.5 and hevcdec 0.1.14 as
  before). Direct output: the VideoCore writes decoded H.264 pictures
  straight into vcdec's buffers through the firmware's shared-memory
  service (bulk transfers if it's missing), keeping no copy in gpu_mem, so
  up to three 1080p h264_vchiq decoders fit at gpu_mem=128; the last
  picture before the end of a stream is no longer lost. The patches
  0001-0003 are as in 0.2.17, so 0021, 0023 and 0027 are unchanged;
  vcdec.h (vcdec_stats is bigger: `direct_on`, `direct`, `after_eos`) and
  the libraries replaced.
- Devkit 0.2.17, `riscos-reelhwaccel-devkit-0.2.17.tgz` (sha256
  8c7b853a0eeca7b4093baa5df65ad1d3755418422661c5edf02864489025d75c, the
  release v0.2.17; includes 0.2.16): vcdec 0.4.4, vcenc 0.1.5, hevcdec
  0.1.14. A finished h264_vchiq stream gives the VideoCore's memory back
  without being closed; every decoder or encoder still open is closed at
  exit (atexit), and `vcdec_close_all`, `vcenc_close_all` and
  `hevcdec_close_all` do the same from a signal handler (UnixLib runs no
  atexit's when a signal ends a program): Reel and ffmpeg call them on a
  crash. `libvcdec.a` has one more object (vcmmal.o, the connection code
  vcdec and vcenc now share). The patches 0001-0003 are as in 0.2.15, so
  0021, 0023 and 0027 are unchanged; the headers (vcdec_stats is bigger)
  and libraries replaced.
- Devkit 0.2.15, `riscos-reelhwaccel-devkit-0.2.15.tgz` (sha256
  fd21f2af8765ea1759a11de6d40e4f4b63dad79577f90f7f0fcca9de1e57ac9e;
  includes 0.2.14): hevcdec 0.1.13 and its hevc_hwdec patch (our 0023,
  the devkit's `ffmpeg/0002-avcodec-hevc_hwdec.patch` unchanged) give the
  HEVC block's frames back to RISC OS once nobody holds them, beyond
  `spare_frames` (default 2) free, where before every frame ever made was
  kept until the decoder closed (14 at 4K 10-bit: about 280MB of memory
  and logical address space). vcenc 0.1.3 (0.2.14): `h264_encvchiq` is
  the devkit's own name now, with profiles by name (`-profile:v main`) as
  well as by number, and no 6 cs at open for `rc_constant`. Patch 0027 is
  the devkit's `ffmpeg/0003-avcodec-h264_encvchiq.patch` made again
  against our series (configure's line moved by 0023, as before; the same
  files result). `include/hwhevcdec.h` (hevcdec_stats is bigger),
  `include/vcenc.h`, both libraries, `README.md` and `COPYING` replaced.
- Devkit 0.2.13, `riscos-reelhwaccel-devkit-0.2.13.tgz` (sha256
  8e37d021ea24ba9c129e7d0575e74299cd491f499e9b43dfa9ea5525258a1457):
  as 0.2.11 below, plus vcenc 0.1.2 (H.264 encoding on the VideoCore, in
  `lib/libvcdec.a`, `include/vcenc.h`) and its FFmpeg patch
  `ffmpeg/0003-avcodec-h264_vchiq-encoder.patch`, our 0027 (made again
  against our series: only configure's line moved). hevcdec 0.1.12 adds a
  row-by-row way to its benchmark. 0001 and 0002 are unchanged.
- Devkit 0.2.11, `riscos-reelhwaccel-devkit-0.2.11.tgz` (sha256
  8a570fb81588ab2577f9f8e19bffa602d8af2b7c9f3ac2e14607fc2d9e945ae1):
  vcdec 0.4.2 (H.264; its contiguous memory never includes the program's
  page at &8000) and hevcdec 0.1.11 (HEVC on the Pi 4's HEVC block, 8-bit
  and 10-bit, up to 4K; 0.1.10's audit fixes; a frame's cache cleaned
  once however often it's converted, `hevcdec_frame_done`, and stats of
  conversions that waited). Its hevc_hwdec patch has `drop_before` and
  `output_hw` (frames handed out unconverted, AV_PIX_FMT_HEVCDEC, for
  `hevcdec_frame_to_i420` / `_half` at show time: reelcore converts them
  straight into the overlay). `lib/libvcdec.a`, `lib/libhevcdec.a`,
  `include/vcdec.h`, `include/hwhevcdec.h`, `include/hevc_ctrls.h`. Patch
  0021 is its `ffmpeg/0001-avcodec-h264_vchiq.patch` and patch 0023 its
  `ffmpeg/0002-avcodec-hevc_hwdec.patch`, both unchanged (0.2.11's
  hevc_hwdec passes the caller's `skip_frame` on, so `AVDISCARD_NONREF`
  keeps the pictures nothing refers to from the block, and counts them:
  the read-only option `skipped`); patch 0022
  (`drop_before` for h264_vchiq) is ours, after 0021. Before: devkit
  0.2.10 (babece2b…), 0.2.8
  (111f82b5…), 0.2.7
  (c65b8ac5…), 0.2.6 (80dbabab…), 0.2.4 (8876f366…), 0.2.1 (749197ad…),
  0.1 (7cfcea8c…).
