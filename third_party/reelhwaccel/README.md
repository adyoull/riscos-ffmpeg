# riscos-reelhwaccel devkit

What FFmpeg and Reel need to decode H.264 on the Raspberry Pi's VideoCore,
and HEVC on the Pi 4's HEVC block, from RISC OS, and (0.2.12) to encode
H.264 on the VideoCore:

| File | What it is |
|---|---|
| `include/vcdec.h`, `include/vcenc.h`, `lib/libvcdec.a` | vcdec: the VideoCore's H.264 decoder through RISC OS's VCHIQ module and the firmware's MMAL service; and (0.2.12) vcenc, its H.264 encoder, the same way. GCCSDK GCC 10, ARMv7, hard float. |
| `ffmpeg/0001-avcodec-h264_vchiq.patch` | FFmpeg 5.1.10's `h264_vchiq` decoder on top of vcdec (`git am`, or `patch -p1`). It applies to plain 5.1.10 and on top of riscos-ffmpeg's series. |
| `include/hwhevcdec.h`, `include/hevc_ctrls.h`, `lib/libhevcdec.a` | hevcdec: the Pi 4's HEVC block (rpivid), driven directly from user mode, fed V4L2 stateless HEVC controls. GCCSDK GCC 10, ARMv7, hard float, NEON. |
| `ffmpeg/0002-avcodec-hevc_hwdec.patch` | FFmpeg 5.1.10's `hevc_hwdec` hwaccel and decoder on top of hevcdec. Apply after 0001; it applies on top of riscos-ffmpeg's series too. |
| `ffmpeg/0003-avcodec-h264_encvchiq.patch` | (0.2.12; renamed in 0.2.14) FFmpeg 5.1.10's `h264_encvchiq` encoder on top of vcenc. Apply after 0001, before or after 0002. |
| `include/hwvideo.h`, `lib/libhwvideo.a` | (0.2.33) hwvideo: one interface over the hardware decoders, using the one this machine has. GCCSDK GCC 10, ARMv7, hard float. |
| `ffmpeg/0004-avcodec-h264_reelhw.patch` | (0.2.33) FFmpeg 5.1.10's `h264_reelhw` decoder on top of hwvideo. Apply after 0001, before or after 0002 and 0003. |

**Core 0 only (0.2.48).** With MWC (RISC OS's multicore support), call
these libraries from a thread on core 0, never from a worker core. They
reach the hardware in SVC mode (OS_EnterOS), which a worker can't enter,
so there it would fault. Where MWC says which core a call is on
(`MWC_CurrentCore`), a call on a worker is now refused instead, with the
library's EINVAL (hevcdec: its ERROR) and an error ending "must be called
on core 0"; the decoder carries on. Giving things back on a worker is
accepted and done at the library's next call on core 0 (or at exit):
frames released or freed, decoders and encoders closed, and hwvideo's
`rgb_stop` and `rgb_free`. So an FFmpeg frame freed on a worker is fine.
Decoded pictures are plain memory once received, and can go to workers.
See the notes at the top of each header.

## hwvideo and h264_reelhw (0.2.33)

`h264_reelhw` decodes H.264 on whichever hardware decoder the machine has,
so a program asks for one decoder and needn't know which:

| Machine | Decoder used |
|---|---|
| Raspberry Pi (VCHIQ) | the VideoCore (vcdec): the same as `h264_vchiq` |
| R-Comp ARMX6 (i.MX6) | (0.2.34) the VPU (coda), with NXP's `vpu_fw_imx6q` (not included: NXP's licence): named by `ReelHWAccel$CODAFirmware`, else (0.2.37) `Choices:ReelHWAccel.vpu_fw_imx6q`, where the Reel package's `!VPUFirmware` installs it |
| RISC OS on Linux (ROL) | (0.2.42, hwvideo 0.6.1) Linux's own stateful V4L2 decoder, whichever the machine has, found by asking each `/dev/video*`: bcm2835-codec on a Pi 3/4 (checked on a Pi 4: every picture within rounding of FFmpeg's), Qualcomm venus/iris on a Windows Dev Kit 2023 (not yet tried). H.264, and HEVC where the device takes it (HEVC on a Pi 4 stays with hevcdec's rpivid). Pictures I420 or NV12 |
| Anything else | refused, so the caller uses `h264` |

- **Configure:** `--enable-reelhw` (GPL), with the devkit's include and lib. Link `-lhwvideo -lhevcdec -lvcdec`.
- **As `h264_vchiq`:** the same frames, refusals (AVERROR(ENOSYS) at open, so the caller can open `h264`), waiting and seeking.
- **Options:**
  - `backend`: `vcdec`, `coda` or (0.2.42) `v4l2`; empty means this machine's. The system variable `ReelHWAccel$Backend` does the same for any program.
  - `zero_copy`: default on.
  - `out_buffers`.
  - (0.2.51) `nv12`: 0 by default. When 1, frames come out as `AV_PIX_FMT_NV12` (`data[0]` Y, `data[1]` the interleaved UV) where the decoder gives NV12 (the VideoCore: for GPUs that read NV12, such as the Pi 4's TFU), and as `yuv420p` where it doesn't (the ARMX6's VPU). Each frame's `format` says which. With `zero_copy` the planes are the decoder's own buffer, and `hwvideo_frame_find(data[0])` finds the frame for `hwvideo_frame_buffer`.
  - `drop_before`: an int64 pts in the packets' time base. Pictures before it are decoded but not output; a flush forgets it until it's given again.
- **The log** (`-v verbose`) says which decoder is used ("H.264 on vcdec (hwvideo 0.3)"), or why none could be ("No hardware H.264 decoder: vcdec: no VCHIQ module (not a Pi); coda: ReelHWAccel$CODAFirmware isn't set (NXP's vpu_fw_imx6q, on an ARMX6)").
- **The ARMX6 (devkit 0.2.34, hwvideo 0.2):**
  - **How it decodes:** packets go into the VPU's stream ring as they arrive. A picture is run when Linux's driver would run one: at the end of the stream, or with two access units queued and the stream more than 512 bytes past the first one's end.
  - **Frames:** each comes from one of `out_buffers` picture buffers (default 6), not cacheable.
    - (0.2.35) `ReelHWAccel$CODACached` makes them cached, cleaned around each run.
    - On the ARMX6 that was slower: 1080p decoding alone 18.1 pictures a second against 23.8, and no quicker to read.
  - **(0.2.35, hwvideo 0.3) The VPU runs while the program works:** `avcodec_receive_frame` starts the next picture and returns, and a later call takes it.
    - Call often: the next picture starts only when the program calls in.
    - An interrupt module (to come) would start it without that.
  - **Speed:** 1080p H.264 decodes at about 24 pictures a second on the ARMX6.
  - **Limits:** one decoder at a time, up to 1920x1088.
  - **(0.2.36, hwvideo 0.4) Between decoders:** the firmware is loaded at a program's first open. At close the VPU is left running, as Linux leaves it, and its memory kept for the program's next decoder (or the same one's after a seek), which reuses what is big enough.
    - So only the first open waits for the firmware and the frame memory (1.4 to 2 s at 1080p on the ARMX6).
    - `hwvideo_close_all` gives it all back, and so does the program's exit. Until then no other program can use the VPU (it is refused and falls back).
    - `ReelHWAccel$CODAKeep` set to `0` stops the VPU and gives everything back at every close, as before.
    - The log says "coda: the firmware still running, opened in N cs" and "coda: N frames ready in N cs (N kept from before)".
  - **(0.2.37, hwvideo 0.4.1) The firmware's file:** `ReelHWAccel$CODAFirmware` if set, else `Choices:ReelHWAccel.vpu_fw_imx6q` (path variables are read with OS_FSControl 37 first). Users without it run `!VPUFirmware`. coda never looks at the i.MX6's registers on a Pi (VCHIQ present) or under RISC OS on Linux (NativeSupport), even with the file there.
  - **(0.2.58, hwvideo 0.18) The next picture from the VPU's interrupt:** with **HWVideoIPU 0.03** loaded, the VPU's interrupt starts the next picture itself, so decoding goes on between the program's calls. **Ship the module with your program and load it before the first open:** `RMEnsure HWVideoIPU 0.03 RMLoad <YourApp$Dir>.HWVideoIPU`, then `RMEnsure HWVideoIPU 0.03 Error …` if you need it. Nothing else changes.
    - It works ahead only on what it has been given: **keep two or more packets queued** (send until `HWVIDEO_AGAIN` / `EAGAIN`, not one packet for each picture received), and let go of pictures once shown.
    - Through FFmpeg, `h264_reelhw` (patch 0004, changed) now takes a waiting packet at each call, a picture ready or not. Take every picture there is (`EAGAIN`) before sending the end (NULL): FFmpeg 5.1's bitstream filter forgets a packet still waiting then.
    - Real times on the ARMX6, a run: 704x396 3.6 ms, 960x540 6.9, 1280x720 11.4. A program looking in every 20 ms has 960x540 and 1280x720 at 50 a second (at most 6 of 400 a picture late); without the module 1280x720 gets 40. While the last pictures before a change of size, or before the end, come out, the program's calls start each run as before.
    - `ReelHWAccel$CODAInterrupt` set to `0` turns it off.
    - The module can't be killed while a program is decoding (error &824452). `*HWVideoIPU` shows its counts.
  - **(0.2.58) A VPU left running by a program that crashed** is taken over at the next `hwvideo_open` if the task that started it (`ReelHWAccel$VPUOwner`) has gone. If it's still there, or was started by an older hwvideo, or by a program that wasn't a Wimp task, the open is refused as before ("already running").
    - (0.2.59, hwvideo 0.19) Its buffers are freed then too (about 29 MB for 960x540), if it also used 0.19 or later. Until the next open they stay, so a program should still close its decoders, or call `hwvideo_close_all`, however it ends: `_exit`, a signal or being killed don't run exit handlers.
    - Another program that was reading those pictures in place must have stopped when the one that decoded them ends.
  - **(0.2.58) Closing on a worker core:** the log callback is dropped at the close, so your log's handle may be freed as soon as `hwvideo_close` (`vcdec_close`, `vcenc_close`, `hevcdec_close`) returns, even though core 0 does the rest later.
  - **(0.2.57, hwvideo 0.17) A size that changes part way:** on the ARMX6 too, a stream may change size (at an access unit with a new SPS) in the same decoder; each frame has its own size. Before 0.2.57 the VPU went on with the first size's frames, giving green, torn pictures and **writing past the end of its buffers**: a program that feeds streams which change quality should rebuild with this. The new SPS must be in the stream; `h264_reelhw` takes it from there, not from new extradata part way.
  - **(0.2.39, hwvideo 0.5) Skipping:** h264_reelhw honours `skip_frame` on the ARMX6. `noref` (AVDISCARD_NONREF, or BIDIR) has the VPU pass over non-reference pictures undecoded; NONINTRA and above skip all but I pictures. A player that's behind catches up faster: the 1080p test clip took the VPU 502 cs instead of 845 with non-reference pictures skipped (59 of 150). Every picture shown stays right. On the Pi, vcdec decodes every picture as before. In hwvideo: `hwvideo_skip`, `hwvideo_stats.skipped`.
  - **(0.2.38, hwvideo 0.4.2) Late pictures:** with `drop_before` ahead of the decoder, a receive runs the VPU picture after picture (up to 20 cs a call) until one is on time, so a player calling at about the picture rate still catches up.
  - **(0.2.36) The close line:** "coda: N runs; the VPU running N cs, idle between runs N cs; no run for want of stream N times, with every picture buffer held N times" says where a decode's time went.
  - **Seeking:** a flush (a seek) ends the sequence and starts again at the next keyframe with its SPS.
  - **(0.2.43, hwvideo 0.7) RGB in hardware:** `hwvideo_frame_to_rgb_start` has IPU2 convert and scale a frame to 32bpp (the desktop's TBGR) into the screen or contiguous memory, while the program carries on; `hwvideo_rgb_poll` at each Wimp poll moves it along (1080p is 2 x 2 tiles). 1080p to 1280x720 in about 30 ms, to 1920x1080 in 44 ms, within 4 of floating point. With h264_reelhw's zero-copy frames, `hwvideo_frame_find(frame->data[0])` gives the hwvideo frame. See hwvideo.h.
  - **(0.2.49, hwvideo 0.11) The GPU's YUV route on every machine:** `hwvideo_frame_buffer` now answers for the Pi's frames too: the VideoCore's (vcdec, held frames in its pools; I420, or NV12 when `config.layout = HWVIDEO_LAYOUT_NV12`, which the Pi 4's TFU needs) and the HEVC block's (hevcdec, SAND128/SAND30 columns: `stride[0]` the column stride, `offset[1]` where UV starts in a column, `x`/`y` the window). `hwvideo_buffer` gained `layout`, `x` and `y`, and `hwvideo_config` gained `layout`: rebuild against the new header. For RISC3D_Present's YUV sources and riscos-mesa's YUV EGLImages: import (base, size) with no CPU access, key by (base, id).
  - **(0.2.47, hwvideo 0.9)** `hwvideo_frame_buffer` gives the whole picture buffer a frame is in: base (4 KB aligned), whole pages, physically contiguous and locked, the planes' offsets and strides, and an id that changes whenever other memory is put at that address. It's for making one EGLImage per buffer, so the GPU can read the decoder's pictures in place. See hwvideo.h.
  - **(0.2.45, hwvideo 0.8) HWVideoIPU** (`modules/HWVideoIPU,ffa`, for the ARMX6): load it (RMEnsure HWVideoIPU 0.03 RMLoad …; 0.03 since 0.2.58, see above) and IPU2's interrupt starts each tile; `hwvideo_rgb_pollword()` then gives a word that becomes non-zero when a conversion ends, for Wimp_Poll (bit 22), so the program sleeps instead of polling. Without it, everything works as before by polling. `*HWVideoIPU` shows its state. (0.2.46) Allocated by ROOL: module and command name HWVideoIPU, errors from &824450.
  - **(0.2.52, hwvideo 0.13) `hwvideo_frame_show`: one call shows a frame on the screen the best way there is.** The program gives the screen rectangles (a Wimp redraw's, in screen pixels) and the picture's scaled size; hwvideo picks the way and `hwvideo_show_way()` says which:
    1. **the GPU** through RISC3D's YUV present (RISC3D 0.18+; on the ARMX6 EtnaRender 0.28+ with the GC320, "Use the 2D core for video" ticked): the VPU's buffer converted and scaled straight onto the screen, about 6–10 ms of GPU time at 1080p;
    2. **IPU2** (the ARMX6): straight onto the screen for one whole rectangle, else into hwvideo's own memory (waited for, once a picture) and the rectangles copied;
    3. **the ARM**, nearest pixel.

    It never waits for the GPU: keep the frame until `hwvideo_show_done(f)` says 1 (give frame N back once N+1 is shown). `hwvideo_show_why()` says why a better way wasn't used. `ReelHWAccel$Show` `ipu` or `cpu` leaves ways out. (0.2.53) The GPU way takes the Pi 4's VideoCore frames too, through V3DRender's NV12 present: open with `config.layout = HWVIDEO_LAYOUT_NV12` (h264_reelhw `-nv12 1`). The Pi's VideoOverlay way and ROL come later. No structure changed shape: programs built against 0.2.51 link unchanged.
  - **(0.2.44, hwvideo 0.7.1)** the decoder's own calls move a conversion on too, so waiting in `avcodec_receive_frame` doesn't stall it. Decoding 1080p with every picture converted alongside runs at about 15.5 pictures a second on the ARMX6 (23 decoding alone): the two share the memory.
- **`h264_vchiq` stays** as it is, for programs that ask for the VideoCore by name.
- **hwvideo on its own:**
  - `hwvideo_probe` and `hwvideo_open` choose the backend.
  - Stream decoders use `hwvideo_send` and `hwvideo_receive`.
  - Frames from any decoder are read with `hwvideo_frame_*`: done, prepare, to I420 whole or halved, 16-bit, the planes in place, release.
  - The HEVC block is driven by FFmpeg's parser, so `hevc_hwdec` keeps its own API. `hwvideo_frame_from_hevcdec` hands its frames out the same way.
  - See `hwvideo.h`.

## FFmpeg

Apply the patch, then configure with:

    --enable-gpl --enable-vchiq --extra-cflags=-I<devkit>/include --extra-ldflags=-L<devkit>/lib

`h264_vchiq` is not FFmpeg's default H.264 decoder; ask for it by name
(`-c:v h264_vchiq`, or `avcodec_find_decoder_by_name("h264_vchiq")`). It
gives ordinary YUV420P frames, in display order with their pts.

- **Refused at open with AVERROR(ENOSYS):** streams the VideoCore can't take, so the caller can open `h264` instead. That covers Baseline/Main/High only; 8-bit 4:2:0 only; at most 1920x1088; 1080p only with gpu_mem of 128 MB or more; and machines without VCHIQ.
- **A failure part way** gives AVERROR_EXTERNAL. After that the decoder takes packets until the end of the stream, then gives EOF.
- **Waiting:** `avcodec_receive_frame` waits for the VideoCore only while its input is full (about one picture's time) or at the end of the stream. Otherwise it gives EAGAIN.
- **Seeking:** `avcodec_flush_buffers` is a seek. After the end of the stream, vcdec creates the decoder again, so nothing is lost.
- **Options:** `sync_receive` (wait for each picture's transfer as it arrives), `gpu_mem_check` (default on), `pci_memory` (default off: see below), `zero_copy` (default on) and `out_buffers` (0: 6 with zero_copy, else 3; up to 16).
- **Zero-copy (devkit 0.2.1, vcdec 0.4.1):** a frame's planes are vcdec's own picture buffer, held until the frame is freed. Frames are read only (`AV_BUFFER_FLAG_READONLY`: `av_frame_make_writable` copies). The decoder has `out_buffers` buffers and keeps 2 for itself, so with the default 6 a caller can keep up to 4 frames at once without copies; beyond that (or from PCI memory) frames are ordinary copies, so the decoder never runs dry. Frames may outlive the decoder: its memory goes with the last of them. Free frames in the thread that decodes.
- **Memory (vcdec 0.4):** pictures arrive in a cacheable Physical Memory Pool and are copied out by LDM 8: 1080p at 82 pictures a second on a Pi 4, against 64 from PCI memory. Without a pool (RISC OS before 5.23, or no contiguous pages) vcdec uses PCI memory and logs why (`-v verbose`). `-pci_memory 1` asks for PCI memory, as an escape hatch.
- **The program's page at &8000 (vcdec 0.4.2, hevcdec 0.1.6):** the pools' contiguous pages never include it. RISC OS may hand over a running program's pages for contiguous memory, copying the program elsewhere, and ARMEABISupport (which recognises a program by that page's physical address) then loses it: stacks left behind, and later an EMT trap ("code 6") in another program. `app_page_moves` in either library's stats counts claims after which the page moved anyway (should be 0). On a RISC OS before 5.29 (which can't be asked to avoid a range) a pool that would include it is refused: vcdec uses PCI memory instead, and hevcdec reports that it has no contiguous memory, saying why (the case the libraries were already built to handle).
- **Direct output (devkit 0.2.18, vcdec 0.4.5-0.4.7):** the VideoCore writes each picture straight into vcdec's buffer, through its shared-memory service (as Linux's vc-sm-cma) and MMAL's zero copy. No picture is bulk-transferred, and the firmware keeps no copy of the output buffers in gpu_mem. It's on by default and needs nothing from the caller. Without the service it falls back to bulk transfers, as before (`VCDEC_NO_DIRECT` turns it off). A program has one connection to that service, whatever the number of decoders. Pi 4, 1080p: 82.4 pictures a second against 79.7 copied out, and 85.7 against 81.0 held.
- **No wait at the start (devkit 0.2.19, vcdec 0.4.9):** the decoder gets its output buffers as soon as it's created. Before, vcdec waited for the decoder's first format change, or 200 cs. With some streams (Reel Edit's clips made by `h264_encvchiq`) that change only comes once the decoder has buffers, so every start waited 2 s. On a Pi 4 the first picture now comes 1-5 cs after the first packet, every picture right. `VCDEC_OUT_AFTER_EFCH` restores the old way. The log says when the format change came, and `vcdec_stats` has the start's timings (`efch_cs`, `efch_aus`, `first_cs`, `efch_waits`).
- **Set up as Linux's driver does (devkit 0.2.25, vcdec 0.4.12):**
  - **Direct input:** the decoder reads the stream straight from vcdec's input buffers (each imported through the shared-memory service, with MMAL's zero copy on the input port), so the stream needs no bulk transfer either. Linux's driver has always done it this way. If the service, an import or the parameter is refused, the stream goes by bulk transfer as before, and the log says so.
  - **Timestamps as given:** VIDEO_VALIDATE_TIMESTAMPS is turned off on the output, as Linux does. Otherwise the firmware may alter a pts so that the pts always increase.
  - **A format change on aspect or colour:** STOP_ON_PAR_COLOUR_CHANGE is set, so a change of pixel aspect ratio or colour space also comes as a format change.
  - An older firmware that doesn't know either setting is logged and the decoder carries on.
  - **Output buffers by bulk transfer: 4 at most.** VCHIQ queues only 4 bulk receives per service before the call queuing a fifth blocks. With direct output (the default), `out_buffers` still goes up to 16.
- **Seeks (devkit 0.2.21, vcdec 0.4.11):** with direct output, `avcodec_flush_buffers` (`vcdec_flush`) makes a new VideoCore decoder rather than flushing the old one. A flush couldn't stop a picture the decoder had already started from arriving after the seek (seen on a Pi 4). A new decoder takes 1-3 cs, about as long as a flush, and the first picture after it comes 3-7 cs later at 1080p.
- **A decoder that stops answering (devkit 0.2.21, vcdec 0.4.10):** if a step of the close gets no reply in 300 cs, the rest isn't tried, so the close waits 3 s rather than 9 (seen in Reel Edit after many re-creates). Buffers the decoder still holds are left to it, since it could still write into them, and the log says so. Its VideoCore memory may stay taken until a restart.
- **Up to three 1080p decoders at once (Pi 4, gpu_mem=128; VCDecTest 0.3.7's Multi):** a decoder takes its share of the VideoCore's memory as its stream starts. With direct output, three 1080p decoders decoded together, every picture right, at 60 pictures a second in all (four 360p ones at 387). Before devkit 0.2.18, one 1080p decoder filled the memory and a second waited. A decoder that finds no room opens without an error but sends nothing: after 5 s it fails (AVERROR_EXTERNAL, "the VideoCore has no memory left for it"). Four 1080p decoders weren't tried. With six open (devkit 0.2.15) the VideoCore stopped answering, so **keep to three `h264_vchiq` at 1080p**, fewer beside an encoder (that mix wasn't measured; a decoder and an encoder together are fine).
- **Memory given back (devkit 0.2.16, vcdec 0.4.3):** at the end of the stream (the EOF taken), vcdec destroys the VideoCore's decoder, so its memory is free while the caller keeps the codec open; a seek (`avcodec_flush_buffers`) creates it again, as after any end. And every vcdec, vcenc and hevcdec still open is closed when the program exits (`atexit`, registered at the first open): on RISC OS nothing else gives them back, so before, a program that exited without closing left the VideoCore's memory (and the pools) taken until a restart. UnixLib doesn't run `atexit` handlers when a signal ends a program (Escape, a crash): a program that handles those can call `vcdec_close_all()`, `vcenc_close_all()` and `hevcdec_close_all()` from its handler.
- **Linking:** add `-lvcdec` after `-lavcodec` when linking programs.

## H.264 encoding: h264_encvchiq (0.2.12; named h264_encvchiq since 0.2.14)

Apply 0003 after 0001 (before or after 0002); `--enable-vchiq` builds the
encoder too, and it links from the same `-lvcdec`. It is never FFmpeg's
default H.264 encoder: ask for it by name (`-c:v h264_encvchiq`, or
`avcodec_find_encoder_by_name("h264_encvchiq")`). (0.2.12 and 0.2.13 called
it `h264_vchiq`, the decoder's name; riscos-ffmpeg asked for its own name, so
users can ask for each and ffmpeg's messages say which one spoke.)

    ffmpeg -c:v h264_vchiq -i in.mp4 -c:v h264_encvchiq -profile:v main -b:v 5M -g 50 -c:a copy out.mp4

- **Input:** YUV420P frames (the ffmpeg command converts others), even sizes up to 1920x1088; 1080p needs gpu_mem of 128 MB or more (`gpu_mem_check`, as the decoder). Refused at open with AVERROR(ENOSYS) otherwise, and for profiles other than baseline, main and high.
- **Output:** Annex B packets, one access unit each, in the frames' order with their pts (no B frames, so dts = pts), keyframes flagged. With global headers (MP4, Matroska) the SPS and PPS are the extradata; otherwise they come at the start of the first packet. A frame with pict_type I is made a keyframe.
- **Settings:** `b` (0, the default: 10 Mbit/s), `g` (0, the default: the encoder's, about 60), `profile` (by name, through a private option, since FFmpeg 5.1's own takes only numbers for H.264: `baseline`, `constrained_baseline`, `main`, `high` (the default); or 66, 578, 77, 100), `level` (default: chosen from the size, rate and bit rate). Private: `rc_constant` (constant bit rate, set once the encoder is running. The Pi 4's firmware refuses it every way, before the enable and after, so there it gives variable, which holds the rate on real content: 1080p30 at 8 Mbit/s came out at 8.04. `-v debug` says what took), `repeat_headers` (the SPS and PPS at the start of every keyframe), `qp_min`, `qp_max`, `in_buffers` (frames with the encoder at once: 0 for 2, up to 4), `pci_memory`, `gpu_mem_check`, and (devkit 0.2.24) `log_messages` (every MMAL message, and what vcenc does, at info level: for a report).
- **Zero copy (devkit 0.2.25, vcenc 0.1.7):** as Linux's driver, the encoder reads each picture straight from vcenc's input buffer and writes each packet straight into its output buffer. Every buffer is imported through the VideoCore's shared-memory service, and MMAL's zero copy is set on both ports, so there are no bulk transfers either way. A packet that comes without zero copy is received as before. If the service, an import or the parameter is refused, that side goes by bulk transfer and the log says so. `VCENC_NO_DIRECT` (in `vcenc_config.flags`) turns it off.
- **An encoder that stops part way (devkit 0.2.24, vcenc 0.1.6):** "No packet from the VideoCore in 5 s" is now followed by "The encoder then: ..." (`vcenc_state`): the input and output buffers it had, the bulk transfers queued and done, and how long since it last sent anything. If a transfer was still queued when it closed, vcenc leaves the output buffers to the VideoCore rather than give memory back that it might still write into (logged; the memory stays taken until a restart).
- **No stop at a colour change (devkit 0.2.31, vcdec 0.4.15):** 0.4.12–0.4.14 told the decoder to stop at a format change carrying aspect or colour information (as Linux's driver does, which then sets its port up again). vcdec doesn't do that, so a stream whose SPS gives its colours (BT.709, as Reel's test clip) stopped after the format change with no pictures. 0.4.15 doesn't ask for the stop (`VCDEC_STOP_ON_PAR` still does, for tests). Take 0.2.31 rather than 0.2.25–0.2.30 for H.264 decoding.
- **Nothing imported above 1 GB (devkit 0.2.30, vcdec 0.4.14, vcenc 0.1.9):** the VideoCore reaches only the first 1 GB of physical memory, so a buffer above it (PCI_RAMAlloc's heap may be, in a large program on a Pi with more memory) isn't imported: that side goes by bulk transfer and the log says why. The open logs "Imported for the VideoCore: physical &…..&…".
- **The shared memory service watched (devkit 0.2.29, vcdec 0.4.13, vcenc 0.1.8):** with zero copy, the program's SMEM service is now read whenever an MMAL dequeue finds nothing, so a message the VideoCore sends on it unasked no longer sits unread until the next import. Such messages are counted (`smem_unasked`, and late replies `smem_stale`, in both libraries' stats, for the whole program), the first few are logged, and the encoder's state line ends "SMEM: N messages from the VideoCore unasked (the last ...)" or "SMEM: nothing unasked".
- **Speed (Pi 4, VCEncTest):** 1080p30 at about 72 frames a second, 720p at about 155; copying a 1080p frame into the encoder's buffer takes about 3.6 ms (a cacheable pool; 12 ms from PCI memory). In riscos-ffmpeg's Convert window (riscos21), a 1280x544 trailer with AAC converted at 3.4x real time with `h264_vchiq` decoding and this encoding, 2.2x with ARM decoding, against 0.66x with libx264 veryfast.
- **Waiting:** `avcodec_receive_packet` waits for the VideoCore only while its input is full or at the end of the stream; otherwise it gives EAGAIN. Opening waits for the SPS and PPS (a few centiseconds); a failure gives AVERROR_EXTERNAL.

## HEVC: hevc_hwdec

Apply 0002 after 0001, then add to the configure line above:

    --enable-libhevcdec --enable-decoder=hevc_hwdec --enable-hwaccel=hevc_hwdec

(`--enable-libhevcdec` needs `--enable-gpl`; it also selects the `hevc`
decoder, which `hevc_hwdec` runs inside.) Link programs with `-lhevcdec`
after `-lavcodec`.

`hevc_hwdec` is FFmpeg's own HEVC decoder with the block doing the
decoding: FFmpeg parses the stream and keeps the reference pictures, the
block decodes each picture, and the decoder gives ordinary YUV420P frames
(YUV420P10 for 10-bit streams, devkit 0.2.5)
(converted from the block's 128-byte column format), with their pts and
cropping applied. Ask for it by name (`-c:v hevc_hwdec`, or
`avcodec_find_decoder_by_name("hevc_hwdec")`).

- **Refused with AVERROR(ENOSYS),** so the caller can open `hevc` instead: anything but 8-bit or 10-bit 4:2:0 (4:2:2, 4:4:4, 12-bit); over 4096x4096; a picture size that grows, or a depth that changes, part way; machines without the block (not a Pi 4).
- **10-bit (devkit 0.2.5, hevcdec 0.1.7):** YUV420P10 frames, exactly `hevc`'s. With `-output_8bit 1` they come out as YUV420P instead, each sample the 10-bit one's top 8 bits (truncated, no dithering): for a player that only shows 8-bit, one conversion instead of two.
- **Keeping the block busy (devkit 0.2.6, hevcdec 0.1.8):** while hevc_hwdec converts a picture, hevcdec starts the block's next phase as soon as the last one finishes, so the next picture is decoded during the copy: each picture now costs the longer of the two, not their sum.
- **4K:** up to 4096x4096. A 3840x2160 frame is 12 MB of contiguous memory (16 MB at 10-bit), and the decoder makes as many as the stream's DPB needs plus those the caller holds. Streams with their parameter sets in the extradata (MP4, MKV) are refused at open; raw streams at their first picture.
- **A picture the block fails on** comes out with `decode_error_flags` set (FFmpeg logs "corrupt decoded frame"); decoding carries on.
- **drop_before (devkit 0.2.7):** as riscos-ffmpeg's h264_vchiq option: a pts in pkt_timebase (default INT64_MIN, off). Pictures with an earlier pts are still decoded by the block (later pictures may refer to them) but are neither converted nor given out. A player that has fallen behind sets it as it goes (two frames behind its clock, or the seek point while seeking), instead of skip_frame, which would keep pictures from the block itself.
- **output_hw (devkit 0.2.8, hevcdec 0.1.9): one copy instead of two.** With `output_hw=1`, `avcodec_receive_frame` gives the pictures unconverted, as `AV_PIX_FMT_HEVCDEC` frames:
  - `data[3]` is the `hevcdec_frame *`;
  - the window is from (`crop_left`, `crop_top`) to (`width`, `height`); FFmpeg has already taken the right and bottom crops off width and height.
  - **Converting at show time:** convert a frame when it is shown, straight into your own buffer, with `hevcdec_frame_to_i420(hevcdec_frame_decoder(f), f, ...)`. For a 10-bit stream use `hevcdec_frame_to_i420_16` for 16-bit samples, or `_i420` for 8-bit. For a 4K picture into an HD-sized overlay use `hevcdec_frame_to_i420_half`: 2x2 means, x a multiple of 4.
  - A conversion waits for the picture if the block is still decoding it.
  - **Lifetime:** each frame holds one of hevcdec's frames (12 MB at 4K) until freed, on the thread that decodes. hevcdec stays open until the decoder is closed and the last frame is freed. While it is open, no other hevcdec can be opened.
  - **Failures:** a picture the block failed is flagged in `decode_error_flags` only if that was known when it was given out.
- **Fixes from a code audit (devkit 0.2.9, hevcdec 0.1.10):**
  - With `output_hw`, frames kept past `avcodec_free_context` no longer make hevcdec log through the freed context when the last one is freed (a use-after-free).
  - A damaged stream marking more than 16 reference pictures is refused (AVERROR_INVALIDDATA for that picture) instead of overrunning the 16-entry DPB list; hevcdec itself refuses pictures with more than 16 references, references outside the DPB, or slices longer than their data.
  - A picture whose slices FFmpeg gave up on part way can no longer be sent with another picture's slices; a frame never given to the block comes out flagged (`decode_error_flags`) rather than as a good picture.
  - A stream whose picture size changes part way (smaller, then back) restarts hevcdec's buffers at each change, so the block never writes motion vectors past one made at the smaller size.
  - A picture refused in pipelined mode no longer lets the next picture take the slice buffer of one the block is still reading.
  - Weighted prediction uses all 16 references (it stopped at 15).
  - `hevcdec_frame_to_i420_half`: 10-bit samples averaging 1022 or more stay 255 (they wrapped to 0, black), and halving to the frame's last chroma row with an odd height doesn't read below it.
  - **API:** `hevcdec_frame_to_i420` now returns an int, like `_16` and `_half`: HEVCDEC_OK, HEVCDEC_UNSUPPORTED for a window outside the frame (or an odd x or y), HEVCDEC_ERROR if the picture can't be finished. Code that ignores the result still compiles and works.
- **Converting on another thread (devkit 0.2.26, hevcdec 0.1.18):** every hevcdec call, the ordinary conversions included, belongs to one thread at a time, since they poll the block and start its next phase. For MWC's worker cores:
  - `hevcdec_frame_prepare(d, f)`, on the decoder's thread, never waits. It returns 1 once the picture is decoded and the frame is ready, 0 while the block is still at it, or HEVCDEC_ERROR. It cleans and invalidates the frame's cache by address, which on a multicore Pi reaches every core's caches.
  - `hevcdec_frame_to_i420_only`, `_16_only` and `_half_only` (no decoder argument) then convert it on any thread, while the decoder's thread goes on. They read only the frame's memory: no SWIs, no cache maintenance, nothing of the decoder's. They return HEVCDEC_OK, HEVCDEC_UNSUPPORTED (bad window) or HEVCDEC_ERROR (not prepared).
  - The decoder's thread has to keep calling hevcdec meanwhile (`hevcdec_frame_done` will do), since the _only calls don't poll the block. **While it waits for another thread's conversion, it must keep polling (`hevcdec_frame_done`, say every millisecond), not just sleep in a condition wait: otherwise the block stops at the end of its current phase and sits idle until the wait ends** (Reel's mwc7 lost up to about 18 ms a picture at 4K 10-bit that way). For scale, on a Pi 4 at 4K 10-bit a picture's phase 2 takes about 13 ms and its phase 1 about 4-5 ms (more at high bit rates), so polling every 1 ms loses at most about 1 ms a phase.
  - Don't give the frame to `hevcdec_decode` or `hevcdec_frame_free`, or close the decoder, while another thread is converting it.
  - On RISC OS on Linux the frames are Linux's: the kernel invalidates each as it comes back, at the DQBUF hevcdec does on the decoder's thread, so prepare has no cache work to do there.
- **Once per picture, and without waiting (devkit 0.2.10, hevcdec 0.1.11):**
  - A frame is cleaned and invalidated once after the block writes it, not on every conversion call: sub-window, halved, history or sprite copies of the same picture pay for it once (about 1.3 ms for a 4K 10-bit frame on a Pi 4).
  - `hevcdec_frame_done(d, f)` says, without waiting, whether a picture is decoded (1) or still in the block (0). It also sees finished phases and starts the next. A player that has fallen behind can show a picture that's done and keep the one on screen rather than wait for one that isn't.
  - `hevcdec_stats` has three more fields at the end: `convert_waits` and `cs_convert_wait` (conversions that waited for their picture, and how long), and `cache_cleans`. Rebuild with the new header: the struct is bigger.
- **skip_frame (devkit 0.2.11):** the caller's `skip_frame` is passed to FFmpeg's HEVC decoder inside before each packet, so it can change as playback goes. At `AVDISCARD_NONREF` the pictures nothing refers to (sub-layer non-reference NAL types, and RASL pictures FFmpeg would skip) are dropped before they're parsed and **never reach the block**: a player that has fallen behind sets it so the block can get ahead, and clears it once caught up. The count is the read-only option `skipped` (`av_opt_get_int(avctx, "skipped", AV_OPT_SEARCH_CHILDREN, &n)`), also logged at close (verbose). Higher levels work too (`NONKEY` leaves only keyframes), but only NONREF pictures are counted.
- **Keeping the memory between films (devkit 0.2.58, hevcdec 0.1.24), off unless the program asks:** most of what opening the block costs is claiming its memory, a page at a time. A program that calls `hevcdec_keep_buffers(max_bytes)` once, on core 0, has the buffers of a closed decoder kept, up to `max_bytes` in all, and the next film of the same size and depth takes them instead of claiming its own. It's hevcdec's own call: nothing changes in `hevc_hwdec`, and no structure changed.
  - What's kept is taken from the machine until it's given back: `hevcdec_keep_buffers(0)` gives it back at once and turns it off. **Call it when no film has been open for a while.** Opening a film of another size gives the old frames back, a buffer that can't be made gives everything kept back and is tried again, and `hevcdec_close_all` and the program's exit give it all back.
  - `hevcdec_kept_bytes()` says how much is kept now.
  - A frame may have the memory of a frame from the film before. Other hardware given a frame's buffer (`hevcdec_frame_buffer`) must have finished with it before the frame is freed, as it always had to.
  - Under RISC OS on Linux the buffers are Linux's: the call is accepted and nothing is kept.
- **Memory and address space (devkit 0.2.15, hevcdec 0.1.13):** every buffer the block uses is its own Physical Memory Pool, which reserves logical address space equal to its size, exactly what's used. At 4K 10-bit that's about 50 MB of working buffers plus 16.6 MB per frame (4K 8-bit: about 12.6 MB per frame; 1080p: about 12 MB plus 3-4 MB per frame). Before 0.2.15, `hevc_hwdec` kept every frame it had ever made until it closed, so a player holding pictures ahead kept its peak for the whole film: 14 frames at 4K 10-bit is about 280 MB. Now frames beyond `spare_frames` (default 8 since 0.2.27; 2 before) that FFmpeg and the caller have let go of are given back to RISC OS (`hevcdec_frame_free`; a frame the block may still read is freed once it's past it). The pool still grows to what's held at once, so **the fewer 4K frames a player keeps decoded ahead, the less it takes**: each is 12.6-16.6 MB of memory and of logical address space.
- **RISC OS on Linux (devkit 0.2.22, hevcdec 0.1.15):** under ROL the HEVC block is Linux's, so hevcdec drives Linux's own rpivid driver (ROL's kernel 6.6.78-17 or later) instead, through V4L2: the same pictures, the same frames (NV12 in 128-byte columns), the same conversions, and nothing to change in a program or in `hevc_hwdec`. hevcdec chooses at `hevcdec_open`: Linux's driver when RISC OS runs on Linux (ROL's IXSupport and NativeSupport) and Linux has an rpivid device, otherwise the block directly as before. `hevcdec_stats.backend` says which (`HEVCDEC_BACKEND_BLOCK` or `HEVCDEC_BACKEND_LINUX`); rebuild with the new header, the struct is bigger. Under ROL:
  - Pi 5 and CM5 have the block too, under Linux (untested yet, like ROL on the Pi 4).
  - **Converting:** on ROL's kernel 6.6.78-18 or later (rpivid with cache hints) the frames are cacheable, as on native RISC OS (hevcdec 0.1.16, devkit 0.2.23): the kernel invalidates each as it comes back, and `cached_frames` works as before. On 6.6.78-17 they're write-combined, and converting them is 3-4 times slower (on a Pi 4: 10 ms a 1080p picture against 2.3 ms; 124 ms against 31 ms at 4K 10-bit).
  - **Showing a frame without converting it:** `hevcdec_frame_export(d, f, &e)` gives the frame as a Linux dmabuf: `e.fd` (hevcdec's: valid until the decoder closes; don't close it), `e.drm_format` ('NV12', or 'P030' for 10-bit), `e.modifier` (`DRM_FORMAT_MOD_BROADCOM_SAND128_COL_HEIGHT(e.col_height)`), the frame's size and bytes. That's what rol-fb's overlay takes (ADDBUF with a modifier). On native RISC OS it gives HEVCDEC_UNSUPPORTED.
  - **A picture in one request (hevcdec 0.1.17, devkit 0.2.25):** all of a picture's slices go to Linux's rpivid together, in one buffer, with the slice parameters as an array, as Linux's own programs send them. That is one job per picture for the driver, and no copy of the slices inside it. If they don't fit one buffer, or the driver's control isn't an array, they go one slice per request as before. `hevcdec_config.slice_by_slice` forces the old way. `hevcdec_stats` has `lx_whole` and `lx_by_slice` at the end.
  - A driver that gives nothing back for 2 s stops the decoder ("Linux's rpivid gave nothing back"); close it and open another.
- **Options:** `output_hw` (above), `drop_before` (above), `output_8bit` (default off; see 10-bit), `spare_frames` (0.2.15; free frames kept for reuse, more go back to RISC OS; 32 keeps them all, as before 0.2.15; default 8 since 0.2.27, 2 before: see below), `clear_frames` (0.2.32; default on: off makes the block's frames without clearing them first, which only a failed picture would show; on the Pi it saves little, since claiming the pages is most of the time), `prealloc_frames` (0.2.28; default 0: frames made as the decoder opens rather than as the first pictures need them, since each claims its pages, about 0.2-0.3 s at 4K; made at `avcodec_open2` when the SPS is in the extradata, as in MP4 and Matroska, else at the first picture; kept, as `spare_frames`; a player passes the number it keeps ahead + 2), `pipelined` (default on: the block decodes while FFmpeg parses the next picture; one picture is held back, so output is a picture later) and `cached_frames` (default on: the block's frames are cacheable, cleaned and invalidated before conversion, about twice as quick to convert).
- **Threads:** the decoder runs FFmpeg's HEVC decoder single-threaded; the parallelism is the block's.
- **Seeking:** `avcodec_flush_buffers` as for `hevc`.
- **Header:** hevcdec's header is `hwhevcdec.h` (devkit 0.2.3; 0.2.2 called it `hevcdec.h`, which clashed with FFmpeg's own `libavcodec/hevcdec.h`). It comes from `-I<devkit>/include`.
- **Speed (Pi 4, 1080p):** about 350 pictures a second through the block when pipelined, about 225 when not.

## vcdec and vcenc on their own

See `vcdec.h`: open, send an access unit with its pts, receive a picture
into your planes (or take it without copying: `vcdec_receive_hold`, then
`vcdec_release`), flush, close. `vcdec_get_stats` says where the output
buffers are (pools or PCI memory) and where the time inside vcdec went.
Nothing waits for the decoder but open, flush and close, so it suits a
Wimp player polled on null events.

`vcenc.h` is the same for encoding: open, send a picture (I420 planes and
strides, with its pts) until the input is full, receive packets, send the
EOS, close. `vcenc_headers` gives the SPS and PPS.

The GNU GPL version 2 (without "or later"), the same licence as Linux's
vchiq-mmal driver: vcdec is a new implementation over RISC OS's VCHIQ
module with its own MMAL client, based on the MMAL message formats as that
driver's headers define them (there's no published specification). It
contains none of the driver's code, but having used it as its reference
it is treated as derived from it. From riscos-reelhwaccel.

hevcdec is GPL version 2 too: it runs Linux's rpivid HEVC driver
(`rpivid_h265.c`, GPL-2.0-or-later) unchanged under a small shim, and
`hevc_hwdec` uses Raspberry Pi's FFmpeg code for filling the V4L2
controls (LGPL 2.1 or later). FFmpeg built with `--enable-libhevcdec` is
GPL.
