#!/bin/bash
# Host tests of the RISC OS-only code, with fakes of the RISC OS SWIs, EGL,
# SDL audio and GL (fake_*.c): built for arm-linux against the
# LINUX_ARM_TEST=1 FFmpeg (stage-linuxarm) and run under the trapping qemu
# (tests/qemu/aligntrap.sh), so they also catch unaligned accesses.
#   egl_outdev_test: libavdevice/riscos_egl.c (the -f egl output device)
#   ffegl_test:      reelcore/reelcore.c (the player core) + ffegl/ffegl.c (its EGL layer)
#   fffront_test:    frontend/fffront.c (!FFmpeg5's icon bar front end), host gcc
#   mesa/run.sh:     ffegl_texture() with riscos-mesa's real libEGL/libOSMesa
# Usage: QEMU=path/to/patched/qemu-arm tests/host/run.sh
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../.." && pwd)
S=$TOP/stage-linuxarm
F=$TOP/src-linuxarm/ffmpeg-5.1.10              # patched source (riscos_egl.c, internal headers)
DEVKIT=${DEVKIT:-$TOP/devkit/riscos-mesa-devkit-$(awk '$1 == "riscos-mesa" {sub(/^v/, "", $2); print $2}' "$TOP/.riscos-deps")}   # (.riscos-deps)
O=$TOP/src-linuxarm/host-tests
SAMPLES=$TOP/tests/qemu/samples
mkdir -p "$O" "$HERE/fake/EGL" "$HERE/fake/KHR" "$HERE/fake/GL"
# riscos-mesa's EGL headers (RISC OS additions and lock_surface), and its
# OpenGL ones (ffegl.c's; the host may have none for ARM)
cp "$DEVKIT"/include/EGL/*.h "$HERE/fake/EGL/"
cp "$DEVKIT"/include/KHR/*.h "$HERE/fake/KHR/"
cp "$DEVKIT"/include/GL/*.h "$HERE/fake/GL/"
CC="arm-linux-gnueabihf-gcc -O1 -g -marm -mno-unaligned-access -mfpu=neon-vfpv3 -DEGL_NO_X11 -I$HERE/fake -I$HERE"
LIBS="-L$S/lib -lavfilter -lpostproc -lavformat -lavcodec -lswscale -lswresample -lavutil -ldav1d -lx264 -lmp3lame \
  -lopus -lvorbisenc -lvorbis -logg -lm -lpthread"

$CC -I$F -c "$F/libavdevice/riscos_egl.c" -o "$O/riscos_egl.o"
$CC -c "$HERE/fake_riscos.c" -o "$O/fake_riscos.o"
$CC -I$S/include -c "$HERE/egl_outdev_test.c" -o "$O/egl_outdev_test.o"
arm-linux-gnueabihf-gcc -no-pie -o "$O/egl_outdev_test" "$O/riscos_egl.o" "$O/fake_riscos.o" \
  "$O/egl_outdev_test.o" $LIBS 2>/dev/null

$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -c "$TOP/reelcore/reelcore.c" -o "$O/reelcore.o"
$CC -I$S/include -I$TOP/reelcore -I$TOP/ffegl -c "$TOP/ffegl/ffegl.c" -o "$O/ffegl.o"
$CC -I$DEVKIT/include -I$DEVKIT/include/SDL2 -c "$HERE/fake_sdl_gl.c" -o "$O/fake_sdl_gl.o"
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$TOP/ffegl -c "$HERE/ffegl_test.c" -o "$O/ffegl_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -o "$O/ffegl_test" "$O/reelcore.o" "$O/ffegl.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/ffegl_test.o" $LIBS 2>/dev/null

bad=0
echo "== versions agree (common/version.h, Makefile, package.sh, build-ffmpeg.sh, !Help)"
"$TOP/tools/check-versions.sh" || bad=1
for clip in h264_aac_640_360.mp4 h264_aac_322_182.mp4 vp9_640_360.webm hevc_322_182.mkv; do
  echo "== egl_outdev_test $clip"
  "$TOP/tests/qemu/aligntrap.sh" "$O/egl_outdev_test" "$SAMPLES/$clip" 2>&1 | grep -v "swscaler\|egl @" || bad=1
done
for clip in h264_aac_640_360.mp4 h264_aac_322_182.mp4; do
  echo "== ffegl_test $clip"
  "$TOP/tests/qemu/aligntrap.sh" "$O/ffegl_test" "$SAMPLES/$clip" 2>&1 | grep -v "swscaler\|reelcore: \|ffegl: " || bad=1
done
# ffegl on a CPU too slow for the video: skipping frames keeps it with the sound
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$TOP/ffegl -I$HERE -c "$HERE/slow_test.c" -o "$O/slow_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -Wl,--wrap=avcodec_send_packet -o "$O/slow_test" "$O/reelcore.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/slow_test.o" $LIBS 2>/dev/null
echo "== slow_test (decoding slower than real time)"
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=12 -f lavfi -i sine=d=12:sample_rate=44100 \
  -c:v libx264 -preset ultrafast -g 25 -c:a aac "$O/gop1s.mp4"
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=12 -f lavfi -i sine=d=12:sample_rate=48000 \
  -c:v libvpx-vp9 -deadline realtime -cpu-used 8 -g 25 -b:v 200k -c:a libopus "$O/gop1s_vp9.webm"
"$TOP/tests/qemu/aligntrap.sh" "$O/slow_test" "$SAMPLES/long_h264_aac_322_184.mp4" "$O/gop1s.mp4" "$O/gop1s_vp9.webm" 2>&1 | grep -v "swscaler" || bad=1

# H.264 that says it reorders fewer pictures than it does (FFmpeg patch 0038),
# and streams of other kinds that say it right
for k in good:bframes=3:ref=4 deep:bframes=7:b-adapt=0:ref=8 flat:bframes=3:b-pyramid=none opengop:bframes=3:open-gop=1 \
  mbaff:bframes=3:interlaced=1 none:bframes=0; do
  ffmpeg -v error -y -f lavfi -i testsrc2=size=320x192:rate=50:duration=4 -c:v libx264 -x264-params "${k#*:}:keyint=50:scenecut=0" \
    "$O/reorder_${k%%:*}.mkv"
done
python3 -I "$HERE/h264_reorder_lie.py" "$O/reorder_good.mkv" "$O/reorder_liar.mkv"
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/reorder_test.c" -o "$O/reorder_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -o "$O/reorder_test" "$O/reelcore.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/reorder_test.o" $LIBS 2>/dev/null
echo "== reorder_test (H.264 whose header says it reorders fewer pictures than it does)"
"$TOP/tests/qemu/aligntrap.sh" "$O/reorder_test" "$O/reorder_good.mkv" "$O/reorder_liar.mkv" 200 \
  "$O"/reorder_{deep,flat,opengop,mbaff,none}.mkv 2>&1 | grep -v "swscaler\|reelcore: " || bad=1

# a stream whose picture rate changes part way, up and down; and ones whose
# rate must be left alone: 23.976, a phone's uneven times, interlaced
for r in 25 50; do
  ffmpeg -v error -y -f lavfi -i testsrc2=size=320x192:rate=$r:duration=5 -c:v libx264 -x264-params bframes=3:keyint=50 \
    -bsf:v h264_mp4toannexb "$O/rate_$r.ts"
done
printf "file '%s'\n" "$O/rate_25.ts" "$O/rate_50.ts" > "$O/rate_up.txt"
printf "file '%s'\n" "$O/rate_50.ts" "$O/rate_25.ts" > "$O/rate_down.txt"
for d in up down; do ffmpeg -v error -y -f concat -safe 0 -i "$O/rate_$d.txt" -c copy "$O/rate_$d.mkv"; done
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x192:rate=24000/1001:duration=5 -c:v libx264 "$O/rate_film.mkv"
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x192:rate=30:duration=6 -vf "setpts=PTS+0.012*sin(N*2.1)/TB,select='gt(mod(n,17),0)'" \
  -fps_mode vfr -c:v libx264 -bf 0 "$O/rate_phone.mkv"
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x192:rate=50:duration=5 -vf interlace -c:v libx264 -flags +ildct+ilme \
  "$O/rate_inter.mkv"
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/rate_test.c" -o "$O/rate_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -o "$O/rate_test" "$O/reelcore.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/rate_test.o" $LIBS 2>/dev/null
echo "== rate_test (the picture rate changing part way)"
"$TOP/tests/qemu/aligntrap.sh" "$O/rate_test" "$O/rate_up.mkv" 0 50 "$O/rate_down.mkv" 0 25 "$O/rate_film.mkv" 23.976 0 \
  "$O/rate_phone.mkv" 0 0 "$O/rate_inter.mkv" 25 0 2>&1 | grep -v "swscaler\|reelcore: " || bad=1

# the sound changing part way (channels, rate): the resampler made again
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/sound_change_test.c" -o "$O/sound_change_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -o "$O/sound_change_test" "$O/reelcore.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/sound_change_test.o" $LIBS 2>/dev/null
ffmpeg -v error -y -f lavfi -i sine=f=440:d=2:sample_rate=48000 -ac 2 -c:a aac -f adts "$O/sc1.aac"
ffmpeg -v error -y -f lavfi -i sine=f=660:d=2:sample_rate=22050 -ac 6 -c:a aac -f adts "$O/sc2.aac"
printf "file '%s'\n" "$O/sc1.aac" "$O/sc2.aac" "$O/sc1.aac" > "$O/sc.txt"   # stereo 48 kHz, 5.1 22.05 kHz, stereo 48 kHz
ffmpeg -v error -y -f lavfi -i testsrc2=size=160x90:rate=25:duration=6 -f concat -safe 0 -i "$O/sc.txt" -map 0:v -map 1:a \
  -c:v libx264 -preset ultrafast -c:a copy -f mpegts "$O/sound_change.ts"   # (as a DVB recording: TS, the ADTS kept)
echo "== sound_change_test (the sound's channels and rate changing part way)"
"$TOP/tests/qemu/aligntrap.sh" "$O/sound_change_test" "$O/sound_change.ts" 6.1 2>&1 | grep -v "reelcore: \|Estimating" || bad=1

# reelcore with the VideoCore's decoder (h264_vchiq, patch 0021): a stand-in for it here
# (reelcore built for the HEVC block's frames, output_hw, as on RISC OS with devkit 0.2.8)
$CC -DREELCORE_HEVCDEC -DREELCORE_HWVIDEO -I$S/include -I$TOP/third_party/reelhwaccel/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore \
  -c "$TOP/reelcore/reelcore.c" -o "$O/reelcore_hb.o"
$CC -DREELCORE_HEVCDEC -DREELCORE_HWVIDEO -I$S/include -I$TOP/third_party/reelhwaccel/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE \
  -c "$HERE/vc_test.c" -o "$O/vc_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -Wl,--wrap=avcodec_find_decoder_by_name \
  -Wl,--wrap=avcodec_open2 -Wl,--wrap=avcodec_send_packet -Wl,--wrap=avcodec_receive_frame -Wl,--wrap=avcodec_free_context -Wl,--wrap=avcodec_flush_buffers -Wl,--wrap=av_opt_set_int -Wl,--wrap=sysconf \
  -o "$O/vc_test" "$O/reelcore_hb.o" "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/vc_test.o" $LIBS 2>/dev/null
echo "== vc_test (the VideoCore for H.264, the HEVC block for HEVC: input full, bursts, refused, switched off, failing part way)"
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=6 -c:v libx265 -preset ultrafast \
  -x265-params log-level=error "$O/hevc6s.mkv"                       # (half its pictures non-reference)
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=6 -c:v libx265 -preset ultrafast \
  -x265-params log-level=error:bframes=0:temporal-layers=0 "$O/hevc6p.mkv"    # (P only: all reference)
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=60:duration=6 -c:v libx265 -preset ultrafast \
  -x265-params log-level=error:bframes=0:temporal-layers=0:keyint=12:min-keyint=12 "$O/hevc6p60.mkv"   # (as VideoToolbox's)
ffmpeg -v error -y -f lavfi -i testsrc2=size=2048x1088:rate=60:duration=1 -c:v libx265 -preset ultrafast \
  -x265-params log-level=error:bframes=0:temporal-layers=0 "$O/hevc2k60.mkv"   # (over 1080p: the block's queue capped)
"$TOP/tests/qemu/aligntrap.sh" "$O/vc_test" "$SAMPLES/long_h264_aac_322_184.mp4" "$SAMPLES/hevc_640_360.mkv" "$O/hevc6s.mkv" \
  "$O/hevc6p.mkv" "$O/hevc6p60.mkv" "$O/hevc2k60.mkv" 2>&1 | grep -v "swscaler" || bad=1

# playback options: speed, fast decoding, sound tracks, picture modes
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/options_test.c" -o "$O/options_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -o "$O/options_test" "$O/reelcore.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/options_test.o" $LIBS -lm 2>/dev/null
echo "== options_test (speed, fast decoding, sound tracks, picture modes)"
"$TOP/tests/qemu/aligntrap.sh" "$O/options_test" "$SAMPLES/long_h264_aac_322_184.mp4" "$SAMPLES/twoaudio_h264_aac_322_184.mp4" 2>&1 |
  grep -v "swscaler\|reelcore: " || bad=1
# halving for big reductions (the mini player): NEON = C byte for byte, and the picture it makes
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/halve_test.c" -o "$O/halve_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -o "$O/halve_test" "$O/reelcore.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/halve_test.o" $LIBS -lm 2>/dev/null
echo "== halve_test (big reductions halved first: NEON vs C, and the picture; 10-bit narrowed)"
"$TOP/tests/qemu/aligntrap.sh" "$O/halve_test" "$SAMPLES/h264_aac_640_360.mp4" "$SAMPLES/hevc_10bit_322_182.mkv" 2>&1 |
  grep -v "swscaler\|reelcore: " || bad=1

# what Reel finds in text: addresses, playlists, yt-dlp -g and -j output (host gcc, sanitizers)
echo "== sources_test (web addresses and yt-dlp's output in text)"
gcc -O1 -g -fsanitize=address,undefined -I"$TOP/player" "$TOP/player/sources.c" "$HERE/sources_test.c" -o "$O/sources_test" &&
  timeout 60 "$O/sources_test" || bad=1   # (a loop that never ends fails too)

# the sound clock in StreamManager's 2048-frame steps, a 30 fps video with 44.1 kHz sound
ffmpeg -v error -y -f lavfi -i testsrc2=size=640x360:rate=30:duration=7 \
  -f lavfi -i sine=frequency=440:duration=7:sample_rate=44100 -c:v libx264 -preset ultrafast -c:a aac -ar 44100 "$O/c30_44k.mp4"
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=60:duration=7 \
  -f lavfi -i sine=frequency=440:duration=7:sample_rate=44100 -c:v libx264 -preset ultrafast -c:a aac -ar 44100 "$O/c60_44k.mp4"
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/clock_test.c" -o "$O/clock_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -Wl,--wrap=avcodec_send_packet -o "$O/clock_test" "$O/reelcore.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/clock_test.o" $LIBS -lm 2>/dev/null
echo "== clock_test (30 and 60 fps against a sound clock moving in 46 ms steps)"
"$TOP/tests/qemu/aligntrap.sh" "$O/clock_test" "$O/c30_44k.mp4" "$O/c60_44k.mp4" 2>&1 | grep -v "reelcore: " || bad=1

# the stats panel drawn into the picture (RGB and YV12)
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/panel_test.c" -o "$O/panel_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -o "$O/panel_test" "$O/reelcore.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/panel_test.o" $LIBS -lm 2>/dev/null
ffmpeg -v error -y -f lavfi -i testsrc2=size=640x360:rate=25:duration=1 -c:v libx264 -preset ultrafast -pix_fmt yuv444p "$O/c444.mp4"
echo "== panel_test (stats drawn into the picture)"
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=1 -c:v mjpeg -pix_fmt yuvj422p "$O/cmjpeg.avi"
ffmpeg -v error -y -i "$O/cmjpeg.avi" -frames:v 1 -vf extractplanes=y -f rawvideo -pix_fmt gray "$O/cmjpeg.y"
"$TOP/tests/qemu/aligntrap.sh" "$O/panel_test" "$O/c30_44k.mp4" "$O/c444.mp4" "$O/cmjpeg.avi" "$O/cmjpeg.y" 2>&1 | grep -v "reelcore: " || bad=1

# subtitles, chapters, turned pictures, frame steps
printf '1\n00:00:01,000 --> 00:00:02,500\nHello <i>there</i>\n\n2\n00:00:03,000 --> 00:00:04,000\n\xe2\x80\x9cQuoted\xe2\x80\x9d \xe2\x80\x94 it\xe2\x80\x99s caf\xc3\xa9\nsecond line\n\n' > "$O/subs.srt"
printf ';FFMETADATA1\n[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=2000\ntitle=Opening\n[CHAPTER]\nTIMEBASE=1/1000\nSTART=2000\nEND=4000\ntitle=Middle\n[CHAPTER]\nTIMEBASE=1/1000\nSTART=4000\nEND=5000\n' > "$O/chapters.txt"
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=5 -f lavfi -i sine=d=5:sample_rate=44100 \
  -i "$O/subs.srt" -i "$O/chapters.txt" -map 0 -map 1 -map 2 -map_metadata 3 -map_chapters 3 -c:v libx264 \
  -preset ultrafast -c:a aac -c:s srt -disposition:s:0 default -metadata:s:s:0 language=eng "$O/subs.mkv"
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=5 -f lavfi -i sine=d=5:sample_rate=44100 \
  -c:v libx264 -preset ultrafast -c:a aac "$O/plain.mp4"
ffmpeg -v error -y -display_rotation 90 -i "$O/plain.mp4" -c copy "$O/turned.mp4"
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=1 -vf setsar=4/3 -c:v libx264 -preset ultrafast "$O/sar43.mp4"
ffmpeg -v error -y -f lavfi -i testsrc2=size=642x180:rate=25:duration=1 -vf setsar=r=1280/1281:max=10000 -c:v libx264 -preset ultrafast "$O/sarnear.mp4"
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=10 -c:v libx264 -preset veryfast -bf 3 \
  -g 250 -keyint_min 250 -sc_threshold 0 -an "$O/gop.mp4"
printf '[Script Info]\nScriptType: v4.00+\nPlayResX: 320\nPlayResY: 180\n\n[V4+ Styles]\nFormat: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\nStyle: Default,Arial,20,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1\n\n[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\nDialogue: 0,0:00:01.00,0:00:02.00,Default,,0,0,0,,{\\b1}Bold{\\b0} words,\\Nwith a comma\\hand space\n' > "$O/subs.ass"
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/sub_test.c" -o "$O/sub_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -o "$O/sub_test" "$O/reelcore.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/sub_test.o" $LIBS -lm 2>/dev/null
echo "== sub_test (subtitles, chapters, turned pictures, frame steps)"
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=21 -c:v libx264 -preset ultrafast -g 25 -an "$O/long21.mp4"
python3 "$HERE/mkpgs.py" "$O/pics.sup" 20                     # Blu-ray picture subtitles, 20 of them
python3 "$HERE/mkcharsubs.py" "$O"                              # greek.srt cyr.srt west.srt turk.srt (code pages), nonum*.srt
mkdir -p "$O/nonum.d" && cp "$O/nonum.srt" "$O/nonum.d/srt"         # (named as on RISC OS: Film/srt)
"$TOP/tests/qemu/aligntrap.sh" "$O/sub_test" "$O/subs.mkv" "$O/plain.mp4" "$O/subs.srt" "$O/turned.mp4" "$O/subs.ass" "$O/gop.mp4" \
  "$O/long21.mp4" "$O/pics.sup" "$O/greek.srt" "$O/cyr.srt" "$O/west.srt" "$O/turk.srt" "$O/nonum.srt" "$O/nonum1253.srt" "$O/nonum.d/srt" \
  "$O/sar43.mp4" "$O/sarnear.mp4" 2>&1 | grep -v "reelcore: " || bad=1

# subtitles and the panel blended with NEON (and their columns and colours
# worked out once): against the C, and every picture drawn the same as with
# the plain C throughout (-DREELCORE_PLAIN_LAYERS)
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/blend_test.c" -o "$O/blend_test.o"
$CC -DREELCORE_PLAIN_LAYERS -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -c "$TOP/reelcore/reelcore.c" -o "$O/reelcore_plain.o" 2>/dev/null
for k in "" _plain; do
  arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -o "$O/blend_test$k" "$O/reelcore$k.o" \
    "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/blend_test.o" $LIBS -lm 2>/dev/null
done
echo "== blend_test (subtitles and the panel blended: NEON against the C, and every picture as with the plain C)"
"$TOP/tests/qemu/aligntrap.sh" "$O/blend_test" || bad=1
b1=$("$TOP/tests/qemu/aligntrap.sh" "$O/blend_test" --frames "$O/long21.mp4" "$O/subs.srt" "$O/pics.sup" "$O/subs.ass" 2>/dev/null | grep MD5)
b2=$("$TOP/tests/qemu/aligntrap.sh" "$O/blend_test_plain" --frames "$O/long21.mp4" "$O/subs.srt" "$O/pics.sup" "$O/subs.ass" 2>/dev/null | grep MD5)
echo "$b1"
[ -n "$b1" ] && [ "$b1" = "$b2" ] || { echo "FAIL: blend_test: the pictures differ from the plain C's ($b2)"; bad=1; }

# RISC OS names typed relative to the current directory (FFmpeg patch 0019): holiday/mp4
# (the hardware decoding test tools and the HEVCHW module moved to
#  riscos-reelhwaccel, with their host tests)

# tools/eabiprobe: ARMEABISupport's versions loaded and on disc, its programs, Iris's copies
arm-linux-gnueabihf-gcc -O1 -marm -mno-unaligned-access -DPROBE_TEST -I$HERE/fake -Wall -no-pie -o "$O/eabiprobe_test" "$TOP/tools/eabiprobe/eabiprobe.c" "$HERE/eabiprobe_test.c"
echo "== eabiprobe_test (ARMEABISupport loaded vs the copies a !Run would load; the verdict)"
"$TOP/tests/qemu/aligntrap.sh" "$O/eabiprobe_test" | grep "FAIL\|eabiprobe_test:" || bad=1

echo "== riscos_name_test (holiday/mp4 as a RISC OS name, Unix names untouched)"
gcc -O1 -g -fsanitize=address,undefined -I"$F/libavformat" "$HERE/riscos_name_test.c" -o "$O/riscos_name_test" &&
  "$O/riscos_name_test" || bad=1

# reelcore from the network (its reader thread) and from two inputs (video and sound apart)
NS=$O/netsamples; mkdir -p "$NS"
cp "$SAMPLES/long_h264_aac_322_184.mp4" "$NS/"
ffmpeg -v error -y -i "$NS/long_h264_aac_322_184.mp4" -map 0:v -c copy "$NS/net_video_only.mp4"
ffmpeg -v error -y -i "$NS/long_h264_aac_322_184.mp4" -map 0:a -c copy "$NS/net_sound_only.m4a"
ffmpeg -v error -y -i "$NS/long_h264_aac_322_184.mp4" -map 0:a -c copy -movflags +faststart "$NS/net_sound_cutonce.m4a"
for i in $(seq 0 39); do printf '%d\n00:00:%02d,123 --> 00:00:%02d,800\nLine %d\n\n' $((i + 1)) $i $i $i; done > "$NS/net_subs.srt"   # (times that aren't whole seconds)
ffmpeg -v error -y -f lavfi -i testsrc2=size=160x90:rate=25:duration=40 -i "$NS/net_subs.srt" -map 0:v -map 1 \
  -c:v libx264 -preset ultrafast -g 25 -c:s srt -disposition:s:0 default "$NS/net_subs.mkv"   # (longer than the read-ahead)
# a live HLS stream (no end): 12 segments of 1 s, each answered 0.3 s late (httpserve.py)
ffmpeg -v error -y -f lavfi -i testsrc2=size=160x90:rate=25:duration=12 -f lavfi -i sine=d=12:sample_rate=44100 \
  -c:v libx264 -preset ultrafast -g 25 -c:a aac -f hls -hls_time 1 -hls_list_size 0 \
  -hls_segment_filename "$NS/live_slow%03d.ts" "$NS/live.m3u8"
sed -i '/#EXT-X-ENDLIST/d;/#EXT-X-PLAYLIST-TYPE/d' "$NS/live.m3u8"
cp "$NS/live.m3u8" "$NS/live_failmid.m3u8"   # (the same live stream; its playlist can't be reloaded for a while)
# a live stream as two playlists: the picture in 2 s segments, the sound in
# 1 s ones (6 back: the picture from 0 s, the sound from 6 s)
ffmpeg -v error -y -f lavfi -i testsrc2=size=160x90:rate=25:duration=12 -c:v libx264 -preset ultrafast -g 25 \
  -f hls -hls_time 2 -hls_list_size 0 -hls_segment_filename "$NS/livev%03d.ts" "$NS/livev.m3u8"
ffmpeg -v error -y -f lavfi -i sine=d=12:sample_rate=44100 -c:a aac \
  -f hls -hls_time 1 -hls_list_size 0 -hls_segment_filename "$NS/livea%03d.ts" "$NS/livea.m3u8"
sed -i '/#EXT-X-ENDLIST/d;/#EXT-X-PLAYLIST-TYPE/d' "$NS/livev.m3u8" "$NS/livea.m3u8"
# 80 s, picture and sound apart (more than the read-ahead)
ffmpeg -v error -y -f lavfi -i testsrc2=size=96x54:rate=10:duration=80 -c:v libx264 -preset ultrafast -g 10 "$NS/long_video_only.mp4"
ffmpeg -v error -y -f lavfi -i sine=d=80:sample_rate=48000 -ac 2 -c:a aac -b:a 32k "$NS/long_sound_only.m4a"
NP=$((20000 + RANDOM % 20000)); : > "$O/net_headers.log"
python3 "$HERE/httpserve.py" "$NP" "$NS" "$O/net_headers.log" >/dev/null 2>&1 & NS1=$!
python3 "$HERE/httpserve.py" $((NP + 1)) --silent >/dev/null 2>&1 & NS2=$!
for i in $(seq 50); do curl -s -o /dev/null "http://127.0.0.1:$NP/" && break; sleep 0.1; done   # (up)
: > "$O/net_headers.log"
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/net_test.c" -o "$O/net_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -Wl,--wrap=avcodec_receive_frame -o "$O/net_test" "$O/reelcore.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/net_test.o" $LIBS -lm 2>/dev/null
echo "== net_test (reelcore: addresses read by a thread; video and sound apart)"
"$TOP/tests/qemu/aligntrap.sh" "$O/net_test" "http://127.0.0.1:$NP" "http://127.0.0.1:$((NP + 1))/x.mp4" "$NS" \
  "$O/net_headers.log" 2>&1 | grep -v "swscaler\|reelcore: \|^\[hls @\|^\[http @" || bad=1
ffmpeg -v error -y -i "$NS/long_h264_aac_322_184.mp4" -c copy -f hls -hls_time 2 -hls_list_size 0 \
  -hls_playlist_type vod "$NS/hlsv.m3u8"                     # (a saved master names it relatively: reel_test P_HLSREL)
echo '<!DOCTYPE html><html><head><title>A video</title></head><body><p>A page about a video.</p></body></html>' > "$NS/page.html"
export REEL_TEST_URL="http://127.0.0.1:$NP"    # Reel's Open address and yt-dlp output (reel_test)

# https through AcornSSL (patch 0018): a stand-in module in the arm-linux build
echo "== https (FFmpeg's AcornSSL backend, with a pass-through stand-in for the module)"
bash "$HERE/https.sh" || bad=1

# the patches reproduce the tested code, and the port's NEON is alignment-safe as written
echo "== check-fresh-tree (patches/ffmpeg on a fresh FFmpeg = the tested tree)"
"$TOP/tools/check-fresh-tree.sh" "$F" || bad=1

# yadif's NEON line filter (FFmpeg patch 0015) against its C, bit for bit
$CC -mfpu=neon -c "$F/libavfilter/arm/vf_yadif_neon.S" -I$F -o "$O/vf_yadif_neon.o"
$CC -O2 -c "$HERE/yadif_test.c" -o "$O/yadif_test.o"
arm-linux-gnueabihf-gcc -no-pie -o "$O/yadif_test" "$O/yadif_test.o" "$O/vf_yadif_neon.o"
echo "== yadif_test (NEON line filter against C)"
"$TOP/tests/qemu/aligntrap.sh" "$O/yadif_test" || bad=1
# ... and whole pictures: ffmpeg -vf yadif with NEON, without (-cpuflags 0), and x86 FFmpeg
echo "== yadif, whole pictures: NEON, C and x86 FFmpeg"
ffmpeg -v error -y -i "$SAMPLES/mv_mpeg2_il.mpg" -f rawvideo -pix_fmt yuv420p "$O/il.yuv"
for vf in yadif=0:0:0 yadif=1:1:0 yadif=2:0:0 yadif=3:1:0; do
  sums=""
  for cpu in "" "-cpuflags 0"; do
    sums="$sums $("$TOP/tests/qemu/aligntrap.sh" "$F/ffmpeg_g" -v error $cpu -f rawvideo -pix_fmt yuv420p -s 322x184 \
      -i "$O/il.yuv" -vf $vf -f rawvideo - | md5sum | cut -c1-32)"
  done
  sums="$sums $(ffmpeg -v error -f rawvideo -pix_fmt yuv420p -s 322x184 -i "$O/il.yuv" -vf $vf -f rawvideo - | md5sum | cut -c1-32)"
  set -- $sums
  if [ "$1" = "$2" ] && [ "$1" = "$3" ]; then echo "  $vf: the same ($1)"; else echo "FAIL: $vf: $sums"; bad=1; fi
done

# HEVC chroma motion compensation in NEON (patch 0016) against the C, and
# whole HEVC decodes: NEON, without (-cpuflags 0) and x86 FFmpeg, picture by picture
$CC -O2 -I$F -c "$HERE/hevc_epel_test.c" -o "$O/hevc_epel_test.o"
arm-linux-gnueabihf-gcc -no-pie -o "$O/hevc_epel_test" "$O/hevc_epel_test.o" -L$S/lib -lavcodec -lavutil -lm -lpthread
echo "== hevc_epel_test (HEVC chroma MC: NEON against C)"
"$TOP/tests/qemu/aligntrap.sh" "$O/hevc_epel_test" || bad=1
# HEVC weight tables that are all defaults (patch 0024): plain prediction used
# for them, real weights still used. x265 clips with weights (a fade, a
# brightness change), and the fade's tables rewritten for every case.
HL="-L$S/lib -lavformat -lavcodec -lswresample -lavutil -ldav1d -lx264 -lmp3lame -lopus -lvorbisenc -lvorbis -logg -lm -lpthread"
for t in hevc_weights_test hevc_reweight; do
  $CC -I$F -I$S/include -c "$HERE/$t.c" -o "$O/$t.o"
  arm-linux-gnueabihf-gcc -no-pie -o "$O/$t" "$O/$t.o" "$O/fake_riscos.o" $HL 2>/dev/null
done
W=(); for d in 8 10; do
  p=yuv420p; [ $d = 10 ] && p=yuv420p10le
  ffmpeg -v error -y -f lavfi -i "testsrc2=size=320x180:rate=25:duration=4,fade=in:0:30,fade=out:60:30" -pix_fmt $p \
    -c:v libx265 -x265-params weightp=1:weightb=1:log-level=error -bf 3 "$O/wfade$d.mkv"
  ffmpeg -v error -y -f lavfi -i "testsrc2=size=320x180:rate=25:duration=4,eq=brightness='0.3*sin(t*3)':eval=frame" -pix_fmt $p \
    -c:v libx265 -x265-params weightp=1:weightb=1:log-level=error -bf 3 "$O/wbright$d.mkv"
  echo "== hevc_reweight wfade$d"
  "$TOP/tests/qemu/aligntrap.sh" "$O/hevc_reweight" "$O/wfade$d.mkv" "$O/rwfade$d.hevc" || bad=1
  for c in wfade$d.mkv rwfade$d.hevc; do
    echo "== hevc_weights_test $c"
    "$TOP/tests/qemu/aligntrap.sh" "$O/hevc_weights_test" "$O/$c" || bad=1
  done
  W+=("$O/wfade$d.mkv" "$O/wbright$d.mkv" "$O/rwfade$d.hevc")
done
# VP9 and AV1 with skip_loop_filter and skip_frame (patch 0026, dav1d's dav1d_riscos_set_skip)
ffmpeg -v error -y -y -f lavfi -i "testsrc2=size=320x180:rate=25:duration=4,noise=alls=12:allf=t" -c:v libsvtav1 -g 50 -preset 10 \
  -svtav1-params scm=0 "$O/sk_av1.mkv" 2>/dev/null                 # (hierarchical: non-reference pictures)
ffmpeg -v error -y -y -f lavfi -i "testsrc2=size=320x180:rate=25:duration=4,noise=alls=12:allf=t" -c:v libvpx-vp9 -g 50 -b:v 300k \
  -lag-in-frames 0 -ts-parameters "ts_number_layers=2:ts_target_bitrate=150,300:ts_rate_decimator=2,1:ts_periodicity=2:ts_layer_id=0,1:ts_layering_mode=2" \
  "$O/sk_vp9.webm"                                                  # (two temporal layers: the upper not referred to)
for c in sk_av1.mkv sk_vp9.webm; do
  ffprobe -v error -select_streams v -show_entries frame=key_frame,pict_type,best_effort_timestamp_time -of csv "$O/$c" > "$O/${c%.*}.csv"
done
ffmpeg -v error -y -skip_frame noref -c:v libdav1d -i "$O/sk_av1.mkv" -f framemd5 "$O/sk_av1.x86noref.fm"
python3 "$HERE/skipcheck.py" times "$O/sk_av1.x86noref.fm" > "$O/sk_av1.refs"
ffmpeg -hide_banner -v info -i "$O/sk_vp9.webm" -c copy -bsf:v trace_headers -f null - 2> "$O/sk_vp9.trace" || true
python3 "$HERE/skipcheck.py" vp9refs "$O/sk_vp9.trace" "$O/sk_vp9.csv" > "$O/sk_vp9.refs" || bad=1
for c in sk_av1.mkv sk_vp9.webm; do
  b=${c%.*}; dec=; [ $b = sk_av1 ] && dec="-c:v libdav1d"
  fm() { "$TOP/tests/qemu/aligntrap.sh" "$F/ffmpeg_g" -v error -threads 1 $1 $2 $dec -i "$O/$c" -f framemd5 -y "$O/$b.$1$2.fm" 2>&1 |
         grep -v "Frame size limit" || true; }
  echo "== $c: skip_loop_filter and skip_frame"
  fm -skip_loop_filter default
  ffmpeg -v error -y $dec -i "$O/$c" -f framemd5 "$O/$b.x86.fm"
  python3 "$HERE/skipcheck.py" same "$O/$b.x86.fm" "$O/$b.-skip_loop_filterdefault.fm" || { echo "FAIL: $c not as the x86 FFmpeg decodes it"; bad=1; }
  for m in noref nointra nokey all; do
    fm -skip_loop_filter $m
    python3 "$HERE/skipcheck.py" lf $m "$O/$b.-skip_loop_filterdefault.fm" "$O/$b.-skip_loop_filter$m.fm" "$O/$b.csv" "$O/$b.refs" || bad=1
  done
  fm -skip_frame nokey
  python3 "$HERE/skipcheck.py" kf "$O/$b.-skip_loop_filterdefault.fm" "$O/$b.-skip_framenokey.fm" "$O/$b.csv" || bad=1
done
for m in noref nointra; do                 # dav1d's own skipping, as the x86 FFmpeg asks for it (when opening)
  "$TOP/tests/qemu/aligntrap.sh" "$F/ffmpeg_g" -v error -threads 1 -skip_frame $m -c:v libdav1d -i "$O/sk_av1.mkv" \
    -f framemd5 -y "$O/sk_av1.sf$m.fm" 2>/dev/null
  ffmpeg -v error -y -skip_frame $m -c:v libdav1d -i "$O/sk_av1.mkv" -f framemd5 "$O/sk_av1.x86sf$m.fm"
  python3 "$HERE/skipcheck.py" same "$O/sk_av1.x86sf$m.fm" "$O/sk_av1.sf$m.fm" &&
    echo "  AV1 skip_frame $m: $(grep -vc '^#' "$O/sk_av1.sf$m.fm") pictures, as the x86 FFmpeg's" || { echo "FAIL: AV1 skip_frame $m"; bad=1; }
done
n=$("$TOP/tests/qemu/aligntrap.sh" "$F/ffmpeg_g" -v error -threads 1 -skip_frame all -i "$O/sk_vp9.webm" -f framemd5 - 2>"$O/sk_vp9.all.err" |
   grep -vc "^#" || true)                 # (ffmpeg itself objects to no pictures at all; the decoder mustn't)
[ "$n" = 0 ] && ! grep -q "vp9 @" "$O/sk_vp9.all.err" && echo "  VP9 skip_frame all: nothing decoded, no errors" ||
  { echo "FAIL: VP9 skip_frame all ($n pictures)"; cat "$O/sk_vp9.all.err"; bad=1; }
# the same switched while decoding, as Reel does when it falls behind
$CC -I$S/include -c "$HERE/skip_switch_test.c" -o "$O/skip_switch_test.o"
arm-linux-gnueabihf-gcc -no-pie -o "$O/skip_switch_test" "$O/skip_switch_test.o" "$O/fake_riscos.o" $HL 2>/dev/null
echo "== skip_switch_test AV1 (libdav1d)"
"$TOP/tests/qemu/aligntrap.sh" "$O/skip_switch_test" "$O/sk_av1.mkv" libdav1d || bad=1
echo "== skip_switch_test VP9"
"$TOP/tests/qemu/aligntrap.sh" "$O/skip_switch_test" "$O/sk_vp9.webm" || bad=1

# HEVC pictures whose loop filter skip_loop_filter skips: no boundary strengths
# worked out for them (patch 0025), and the pictures as the x86 FFmpeg's
$CC -I$F -I$S/include -c "$HERE/hevc_skipbs_test.c" -o "$O/hevc_skipbs_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=ff_hevc_deblocking_boundary_strengths -o "$O/hevc_skipbs_test" \
  "$O/hevc_skipbs_test.o" "$O/fake_riscos.o" $HL 2>/dev/null
for m in default nonref nonkey all; do
  echo "== hevc_skipbs_test $m"
  "$TOP/tests/qemu/aligntrap.sh" "$O/hevc_skipbs_test" "$O/wfade8.mkv" $m || bad=1
done
echo "== HEVC with skip_loop_filter: ffmpeg_g and x86 FFmpeg"
for m in noref bidir nointra nokey all; do
  for clip in "$O/wfade8.mkv" "$SAMPLES/hevc_322_182.mkv"; do
    pics() { grep -v "^#" | awk -F, '{print $NF}' | md5sum | cut -c1-32; }
    a=$("$TOP/tests/qemu/aligntrap.sh" "$F/ffmpeg_g" -v error -skip_loop_filter $m -i "$clip" -f framemd5 - | pics)
    c=$(ffmpeg -v error -skip_loop_filter $m -i "$clip" -f framemd5 - | pics)
    if [ "$a" = "$c" ]; then echo "  ${clip##*/} $m: the same ($a)"; else echo "FAIL: ${clip##*/} $m: $a $c"; bad=1; fi
  done
done
echo "== HEVC decodes: NEON, C and x86 FFmpeg"
for clip in "$SAMPLES"/{mv_hevc.mkv,hevc_322_182.mkv,hevc_640_360.mkv} "${W[@]}"; do
  pics() { grep -v "^#" | awk -F, '{print $NF}' | md5sum | cut -c1-32; }
  a=$("$TOP/tests/qemu/aligntrap.sh" "$F/ffmpeg_g" -v error -i "$clip" -f framemd5 - | pics)
  b=$("$TOP/tests/qemu/aligntrap.sh" "$F/ffmpeg_g" -v error -cpuflags 0 -i "$clip" -f framemd5 - | pics)
  c=$(ffmpeg -v error -i "$clip" -f framemd5 - | pics)
  if [ "$a" = "$b" ] && [ "$a" = "$c" ]; then echo "  ${clip##*/}: the same ($a)"; else echo "FAIL: ${clip##*/}: $a $b $c"; bad=1; fi
done

# scaling to RGB32 in NEON (patch 0017) against the C
$CC -O2 -I$F -c "$HERE/swscale_rgb_test.c" -o "$O/swscale_rgb_test.o"
arm-linux-gnueabihf-gcc -no-pie -o "$O/swscale_rgb_test" "$O/swscale_rgb_test.o" -L$S/lib -lswscale -lavutil -lm -lpthread
echo "== swscale_rgb_test (fast bilinear to RGBA/BGRA: NEON against C)"
"$TOP/tests/qemu/aligntrap.sh" "$O/swscale_rgb_test" || bad=1

# reelcore's deinterlacing (Auto/On/Off) against x86 FFmpeg's yadif
ffmpeg -v error -y -i "$SAMPLES/mv_h264_mbaff.mkv" -vf yadif=0:-1:1 -f rawvideo -pix_fmt yuv420p "$O/mbaff_yadif.yuv"
ffmpeg -v error -y -i "$SAMPLES/mv_h264_mbaff.mkv" -f rawvideo -pix_fmt yuv420p "$O/mbaff_plain.yuv"
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/deint_test.c" -o "$O/deint_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -o "$O/deint_test" "$O/reelcore.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/deint_test.o" $LIBS -lm 2>/dev/null
echo "== deint_test (reelcore: deinterlacing Auto, On, Off)"
"$TOP/tests/qemu/aligntrap.sh" "$O/deint_test" "$SAMPLES/mv_h264_mbaff.mkv" "$O/mbaff_yadif.yuv" "$O/mbaff_plain.yuv" \
  "$SAMPLES/long_h264_aac_322_184.mp4" 2>&1 | grep -v "swscaler\|reelcore: " || bad=1

# sleeping between pictures (ffegl_idle_time) against polling flat out
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$TOP/ffegl -I$HERE -c "$HERE/idle_test.c" -o "$O/idle_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -Wl,--wrap=avcodec_send_packet -o "$O/idle_test" "$O/reelcore.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/idle_test.o" $LIBS -lm 2>/dev/null
echo "== idle_test (sleeping until the next picture is due)"
"$TOP/tests/qemu/aligntrap.sh" "$O/idle_test" "$SAMPLES/long_h264_aac_322_184.mp4" 2>&1 | grep -v "swscaler\|reelcore: \|ffegl: " || bad=1

# Reel (player/reel.c) on reelcore alone (no EGL), fake Wimp, fake SDL audio
$CC -Werror=implicit-function-declaration -DREEL_TEST -DREEL_NO_MAIN -I$S/include -I$DEVKIT/include -I$TOP/reelcore -I$TOP/ffegl -c "$TOP/player/reel.c" -o "$O/reel.o"
$CC -c "$TOP/player/sources.c" -o "$O/sources.o"
$CC -DFAKE_SDL_ONLY -I$DEVKIT/include -I$DEVKIT/include/SDL2 -I$HERE -c "$HERE/fake_sdl_gl.c" -o "$O/fake_sdl_only.o"
$CC -I$S/include -I$DEVKIT/include -I$TOP/reelcore -I$TOP/ffegl -I$HERE -c "$HERE/reel_test.c" -o "$O/reel_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -Wl,--wrap=fflush -o "$O/reel_test" "$O/reel_test.o" "$O/reel.o" "$O/sources.o" \
  "$O/reelcore.o" "$O/fake_sdl_only.o" $LIBS 2>/dev/null
echo "== reel_test (the player, scripted desktop)"
env 'Reel$Log'="$O/reel.log" "$TOP/tests/qemu/aligntrap.sh" "$O/reel_test" "$SAMPLES/long_h264_aac_322_184.mp4" "$SAMPLES/h264_aac_640_360.mp4" "$SAMPLES/twoaudio_h264_aac_322_184.mp4" 2>&1 |
  grep -v "swscaler\|reelcore: \|ffegl: " || bad=1
grep -q "long_h264_aac_322_184.mp4?expire=1790000000.*sig=.*END" "$O/net_headers.log" ||
  { echo "FAIL: reel_test: the long pasted address didn't reach the server whole"; bad=1; }
grep -q "ReelTest-UA/1.0" "$O/net_headers.log" ||
  { echo "FAIL: reel_test: Reel\$UserAgent didn't reach the server"; bad=1; }

# Reel again with the sound going straight to (fake) SharedSoundBuffer, as on RISC OS
$CC -DREELCORE_SSB -I$HERE/fake -I$S/include -I$DEVKIT/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -c "$TOP/reelcore/reelcore.c" -o "$O/reelcore_ssb.o"
# the sound from an input of its own going quiet for 3 s (the network buffering)
ffmpeg -v error -y -f lavfi -i testsrc2=size=160x90:rate=25:duration=8 -c:v libx264 -preset ultrafast -g 25 "$O/gap_video.mp4"
ffmpeg -v error -y -f lavfi -i sine=d=8:sample_rate=48000 -ac 2 -c:a libopus "$O/gap_sound.mka"
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/sound_gap_test.c" -o "$O/sound_gap_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -Wl,--wrap=av_read_frame -o "$O/sound_gap_test" \
  "$O/sound_gap_test.o" "$O/reelcore_ssb.o" "$O/fake_sdl_only.o" $LIBS 2>/dev/null
echo "== sound_gap_test (SharedSoundBuffer: the sound from its own input late for 3 s)"
"$TOP/tests/qemu/aligntrap.sh" "$O/sound_gap_test" "$O/gap_video.mp4" "$O/gap_sound.mka" 8 2>&1 | grep -v "reelcore: " || bad=1
# some of the sound missing from the file: silence for it, the picture and the sound together after it
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/sound_lost_test.c" -o "$O/sound_lost_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -Wl,--wrap=SDL_QueueAudio -o "$O/sound_lost_test" "$O/reelcore.o" \
  "$O/fake_sdl_gl.o" "$O/fake_riscos.o" "$O/sound_lost_test.o" $LIBS 2>/dev/null
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=12 \
  -f lavfi -i "aevalsrc='if(gte(t,6),0.5,0.002)*sin(2*PI*440*t)':s=48000:d=12" -c:v libx264 -preset ultrafast -g 25 -c:a aac -ac 2 \
  "$O/sl_src.mkv"
ffmpeg -v error -y -i "$O/sl_src.mkv" -c copy -bsf:a "noise=drop='between(pts*tb,2,4)'" -f mpegts "$O/sl_lost.ts"
ffmpeg -v error -y -i "$O/sl_src.mkv" -c copy -bsf:a "noise=drop='lt(pts*tb,3)'" "$O/sl_late.mkv"
ffmpeg -v error -y -t 6 -i "$O/sl_src.mkv" -c copy -f mpegts "$O/sl_1.ts"
ffmpeg -v error -y -ss 6 -i "$O/sl_src.mkv" -c copy -output_ts_offset 1006 -f mpegts "$O/sl_2.ts"
cat "$O/sl_1.ts" "$O/sl_2.ts" > "$O/sl_jump.ts"
echo "== sound_lost_test (sound missing from the file: silence, not the picture late from there on)"
"$TOP/tests/qemu/aligntrap.sh" "$O/sound_lost_test" "$O/sl_lost.ts" "$O/sl_late.mkv" "$O/sl_jump.ts" 2>&1 | grep -v "reelcore: " || bad=1

# h264_reelhw itself (patches 0033, 0037), with a stand-in for hwvideo
RHI="-I$TOP/third_party/reelhwaccel/include"
$CC -DHAVE_AV_CONFIG_H -I$F $RHI -c "$F/libavcodec/reelhwdec.c" -o "$O/reelhwdec.o"
$CC -I$F $RHI -c "$HERE/reelhw_test.c" -o "$O/reelhw_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -o "$O/reelhw_test" "$O/reelhw_test.o" "$O/reelhwdec.o" "$O/fake_riscos.o" $LIBS 2>/dev/null
echo "== reelhw_test (h264_reelhw: waiting for the hardware, and not)"
"$TOP/tests/qemu/aligntrap.sh" "$O/reelhw_test" "$SAMPLES/long_h264_aac_322_184.mp4" || bad=1

# reelcore_open_io: a stream read through the caller's callbacks (a web
# browser's Media Source Extensions), cut as MSE carries it by FFmpeg's DASH muxer
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=20 -f lavfi -i sine=d=20:sample_rate=48000 \
  -c:v libx264 -preset ultrafast -g 25 -keyint_min 25 -c:a aac -ac 2 "$O/io_src.mp4"
rm -rf "$O/io_dash" && mkdir -p "$O/io_dash"
ffmpeg -v error -y -i "$O/io_src.mp4" -map 0:v -map 0:a -c copy -f dash -seg_duration 2 -use_template 1 -use_timeline 0 \
  -init_seg_name 'init-$RepresentationID$.m4s' -media_seg_name 'chunk-$RepresentationID$-$Number%05d$.m4s' \
  "$O/io_dash/manifest.mpd"
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/io_test.c" -o "$O/io_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -o "$O/io_test" "$O/io_test.o" \
  "$O/reelcore.o" "$O/fake_sdl_only.o" "$O/fake_riscos.o" $LIBS 2>/dev/null
echo "== io_test (reelcore_open_io: MSE-style segments through callbacks, arriving, seeking, closing)"
"$TOP/tests/qemu/aligntrap.sh" "$O/io_test" "$O/io_src.mp4" "$O/io_dash" 2>&1 | grep -v "swscaler\|reelcore: \|mov,mp4\|Consider increasing" || bad=1

# reelcore_use_cores: the Pi 4's worker cores through MWC (UnixLib rc9's
# calls, this test's own; sysconf wrapped for the processor count)
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/cores_test.c" -o "$O/cores_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -Wl,--wrap=sysconf -Wl,--wrap=sws_scale -Wl,--wrap=sws_scale_frame -Wl,--wrap=pthread_create -o "$O/cores_test" "$O/cores_test.o" \
  "$O/reelcore.o" "$O/fake_sdl_only.o" "$O/fake_riscos.o" $LIBS 2>/dev/null
echo "== cores_test (reelcore_use_cores: decoder threads on MWC's worker cores, the same pictures, the reader at home)"
"$TOP/tests/qemu/aligntrap.sh" "$O/cores_test" "$SAMPLES/vp9_640_360.webm" "$SAMPLES/av1_640_360.mkv" "$SAMPLES/h264_aac_640_360.mp4" "$SAMPLES" 2>&1 |
  grep -v "swscaler\|reelcore: \|mov,mp4\|libdav1d @" || bad=1

# seeking far in an MKV without an index (no Cues): a few seconds read, not the file
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=300 -f lavfi -i sine=d=300:sample_rate=48000 \
  -c:v mpeg2video -g 12 -b:v 800k -c:a ac3 -b:a 96k "$O/mkv_cues.mkv"
python3 -I "$HERE/mkv_nocues.py" "$O/mkv_cues.mkv" "$O/mkv_nocues.mkv"
$CC -I$S/include -I$DEVKIT/include/SDL2 -I$TOP/reelcore -I$HERE -c "$HERE/mkv_seek_test.c" -o "$O/mkv_seek_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -Wl,--wrap=read -Wl,--wrap=__fstat64_time64 -o "$O/mkv_seek_test" "$O/mkv_seek_test.o" \
  "$O/reelcore.o" "$O/fake_sdl_only.o" "$O/fake_riscos.o" $LIBS 2>/dev/null
echo "== mkv_seek_test (an MKV without Cues: far seeks find their place by the bytes)"
"$TOP/tests/qemu/aligntrap.sh" "$O/mkv_seek_test" "$O/mkv_nocues.mkv" "$O/mkv_cues.mkv" 300 2>&1 | grep -v "swscaler\|reelcore: " || bad=1
$CC -DFAKE_SSB -I$S/include -I$DEVKIT/include -I$TOP/reelcore -I$TOP/ffegl -I$HERE -c "$HERE/reel_test.c" -o "$O/reel_ssb_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -Wl,--wrap=fflush -o "$O/reel_ssb_test" "$O/reel_ssb_test.o" "$O/reel.o" "$O/sources.o" \
  "$O/reelcore_ssb.o" "$O/fake_sdl_only.o" $LIBS 2>/dev/null
echo "== reel_ssb_test (the player, sound through SharedSoundBuffer; Reel\$DirectDraw 0: every picture plotted)"
rm -f "$O/reel_ssb.log"
env 'Reel$Log'="$O/reel_ssb.log" 'Reel$DirectDraw'=0 "$TOP/tests/qemu/aligntrap.sh" "$O/reel_ssb_test" "$SAMPLES/long_h264_aac_322_184.mp4" "$SAMPLES/h264_aac_640_360.mp4" "$SAMPLES/twoaudio_h264_aac_322_184.mp4" 2>&1 |
  grep -v "swscaler\|reelcore: \|ffegl: " || bad=1
# the log (Reel$Log): what was opened, the sound stream, the once-a-second lines, quit
for want in "Reel log" "module SharedSoundBuffer" "open .*long_h264_aac_322_184" "playing: h264" \
            "SharedSoundBuffer stream" "sound starts" "SSB playing" "nulls, .* pictures in" "ms a picture: decode .*convert" "full screen on" \
            "report: That's a directory" "close: pos" "quit" "MWC: forward word given" "clock: 'slow' (2) held at 'fast' (0)" \
            "clock: 'slow' put back to 2" "clock: 'slow' already 'fast'" "clock: 'slow' changed to 1 while held"; do
  grep -q "$want" "$O/reel_ssb.log" || { echo "  the log has no \"$want\""; bad=1; }
done
echo "  log: $(wc -l < "$O/reel_ssb.log") lines"
echo "== reel_ssb_test, video read 1 s ahead of the sound (the trailer's freeze); no MWC, no Portable_Speed2, Reel\$ClockHold 0"
env REEL_TEST_NO_MWC=1 'Reel$ClockHold'=0 "$TOP/tests/qemu/aligntrap.sh" "$O/reel_ssb_test" "$SAMPLES/chunky_h264_aac_322_184.mp4" "$SAMPLES/h264_aac_640_360.mp4" 2>&1 |
  grep -v "swscaler\|reelcore: \|ffegl: " || bad=1

# ReelEGL: the same player drawing through (fake) EGL surfaces
$CC -DFFEGL_NO_TEXTURE -I$HERE/fake -I$S/include -I$TOP/reelcore -I$TOP/ffegl -c "$TOP/ffegl/ffegl.c" -o "$O/ffegl_notex.o"
$CC -Werror=implicit-function-declaration -DREEL_EGL -DREEL_TEST -DREEL_NO_MAIN -I$HERE/fake -I$S/include -I$DEVKIT/include -I$TOP/reelcore -I$TOP/ffegl -c "$TOP/player/reel.c" -o "$O/reelegl.o"
$CC -DFAKE_EGL_ONLY -I$HERE/fake -I$S/include -I$TOP/reelcore -I$TOP/ffegl -c "$HERE/fake_riscos.c" -o "$O/fake_egl_only.o"
$CC -DREEL_EGL -I$HERE/fake -I$S/include -I$DEVKIT/include -I$TOP/reelcore -I$TOP/ffegl -I$HERE -c "$HERE/reel_test.c" -o "$O/reelegl_test.o"
arm-linux-gnueabihf-gcc -no-pie -Wl,--wrap=av_gettime_relative -Wl,--wrap=fflush -o "$O/reelegl_test" "$O/reelegl_test.o" "$O/reelegl.o" "$O/sources.o" \
  "$O/reelcore.o" "$O/ffegl_notex.o" "$O/fake_sdl_only.o" "$O/fake_egl_only.o" $LIBS 2>/dev/null
echo "== reelegl_test (the EGL build of the player, scripted desktop, fake EGL)"
rm -f "$O/reelegl.log"
env 'ReelEGL$Log'="$O/reelegl.log" "$TOP/tests/qemu/aligntrap.sh" "$O/reelegl_test" "$SAMPLES/long_h264_aac_322_184.mp4" "$SAMPLES/h264_aac_640_360.mp4" "$SAMPLES/twoaudio_h264_aac_322_184.mp4" 2>&1 |
  grep -v "swscaler\|reelcore: \|ffegl: " || bad=1
for want in "ReelEGL log" "EGL surface .*work area" "EGL surface .*screen" "SDL audio driver" \
            "GPU presentation: surface on the player.s window (work area)" "GPU presentation: surface on the picture.s own window" "GPU presentation: surface on the full screen window" "work area surfaces aren.t shown by the GPU here" \
            "GPU presentation: the GPU shows the picture" "GPU presentation: the GPU doesn't show this window itself"; do
  grep -q "$want" "$O/reelegl.log" || { echo "  the log has no \"$want\""; bad=1; }
done
kill $NS1 $NS2 2>/dev/null
unset REEL_TEST_URL

# The Convert window's ffmpeg command lines, built from real ffprobe output (its own
# query) and run by the ARM ffmpeg 5.1; the results checked with ffprobe
echo "== convert commands (the Convert window's presets through ffmpeg 5.1)"
gcc -O1 -I"$HERE/fake" -I"$TOP/frontend" "$HERE/convert_cmds.c" "$TOP/frontend/convert.c" -o "$O/convert_cmds" 2>/dev/null
CV=$O/convert; mkdir -p "$CV"
ffmpeg -v error -y -f lavfi -i testsrc2=size=1280x720:rate=25:duration=4 -f lavfi -i sine=frequency=440:duration=4 \
  -c:v libx264 -crf 30 -preset ultrafast -c:a aac "$CV/hd.mp4"
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=25:duration=2 -vf scale=321:181 -pix_fmt yuv444p -c:v ffv1 "$CV/odd.mkv"
convert_case() {    # name src out want-video want-height want-audio want-duration settings...
  local name=$1 src=$2 out=$3 wv=$4 wh=$5 wa=$6 wd=$7; shift 7
  ffprobe -v error -of compact=p=0 -show_entries \
    format=duration:stream=codec_type,codec_name,width,height,r_frame_rate,field_order,channels,sample_rate "$src" > "$CV/probe.txt"
  local args; args=$("$O/convert_cmds" "$CV/probe.txt" "$src" "$CV/$out" "$@" 2>"$CV/desc.txt") ||
    { echo "FAIL: $name: $(cat "$CV/desc.txt")"; bad=1; return; }
  rm -f "$CV/$out"
  if ! "$TOP/tests/qemu/aligntrap.sh" "$F/ffmpeg_g" $args > "$CV/progress.txt" 2> "$CV/err.txt"; then
    echo "FAIL: $name: ffmpeg: $(head -3 "$CV/err.txt")"; bad=1; return
  fi
  grep -q "^out_time_us=" "$CV/progress.txt" && grep -q "^progress=end" "$CV/progress.txt" ||
    { echo "FAIL: $name: no -progress lines"; bad=1; }
  local v h a d
  v=$(ffprobe -v error -select_streams v:0 -show_entries stream=codec_name -of csv=p=0 "$CV/$out")
  h=$(ffprobe -v error -select_streams v:0 -show_entries stream=height -of csv=p=0 "$CV/$out")
  a=$(ffprobe -v error -select_streams a:0 -show_entries stream=codec_name -of csv=p=0 "$CV/$out")
  d=$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$CV/$out")
  if [ "$v" = "$wv" ] && [ "$h" = "$wh" ] && [ "$a" = "$wa" ] && awk -v d="$d" -v w="$wd" 'BEGIN { exit !(d > w - 0.3 && d < w + 0.3) }'; then
    echo "  $name: $out: ${v:-no video}${h:+ ${h} lines}, ${a:-no sound}, ${d%????} s  ($(sed 's/^  //' "$CV/desc.txt"))"
  else
    echo "FAIL: $name: $out: video '$v' $h lines, sound '$a', $d s (want '$wv' $wh, '$wa', $wd s)"; bad=1
  fi
}
convert_case "for playing here"   "$CV/hd.mp4" a.mp4 h264 720 aac 4 preset=0
convert_case "480 lines"          "$CV/hd.mp4" b.mp4 h264 480 aac 4 preset=0 size=4
convert_case "sound only: MP3"    "$CV/hd.mp4" c.mp3 "" "" mp3 4 preset=3
convert_case "sound only: AAC"    "$CV/hd.mp4" d.m4a "" "" aac 4 preset=4
convert_case "MKV, 0:01 to 0:03"  "$CV/hd.mp4" e.mkv h264 720 aac 2 preset=1 format=1 from=0:01 to=3
convert_case "silent, balanced"   "$CV/hd.mp4" f.mp4 h264 360 "" 4 preset=1 size=5 sound=0 speed=2 quality=0
convert_case "interlaced MPEG-2"  "$SAMPLES/mv_mpeg2_il.mpg" g.mp4 h264 184 "" 2 preset=2
convert_case "HEVC"               "$SAMPLES/hevc_322_182.mkv" h.mp4 h264 182 "" 1 preset=0
convert_case "odd size"           "$CV/odd.mkv" i.mp4 h264 180 "" 2 preset=1

echo "== fffront_test (the icon bar front end, on this host)"
gcc -O1 -DFFFRONT_NO_MAIN -I"$HERE/fake" -I"$TOP/frontend" "$TOP/frontend/fffront.c" "$TOP/frontend/convert.c" \
  "$HERE/fffront_test.c" -o "$O/fffront_test" 2>/dev/null && "$O/fffront_test" || bad=1
# the Convert window: 32-bit ARM like RISC OS (the Wimp's blocks hold pointers), under the trapping qemu
echo "== convert_test (!FFmpeg5's Convert window, scripted desktop)"
arm-linux-gnueabihf-gcc -O1 -g -marm -mno-unaligned-access -DFFFRONT_NO_MAIN -DCONV_HOST_PATHS -DCONV_TEST \
  -I"$HERE/fake" -I"$TOP/frontend" "$TOP/frontend/fffront.c" "$TOP/frontend/convert.c" "$HERE/convert_test.c" \
  -o "$O/convert_test" 2>/dev/null && "$TOP/tests/qemu/aligntrap.sh" "$O/convert_test" || bad=1
# !VPUFirmware's vpufw: NXP's firmware-imx stand-in, downloaded, the licence
# asked about, the firmware checked and installed (bzip2 only: the host's
# FFmpeg has no zlib)
echo "== vpufw (!VPUFirmware: the firmware fetched and installed only once its licence is accepted)"
arm-linux-gnueabihf-gcc -O1 -g -marm -mno-unaligned-access -I$TOP/vpufw -I$F -c "$F/libavformat/protocols.c" \
  -o "$O/vpufw_protocols.o" &&
arm-linux-gnueabihf-gcc -O1 -g -marm -mno-unaligned-access -DVPUFW_NO_GZIP -I$TOP/third_party/bzip2 -I$S/include \
  -o "$O/vpufw" "$TOP/vpufw/vpufw.c" "$O/vpufw_protocols.o" \
  "$TOP"/third_party/bzip2/{blocksort,bzlib,compress,crctable,decompress,huffman,randtable}.c \
  -L$S/lib -lavformat -lavcodec -lswresample -lavutil -lm -lpthread "$TOP/src-linuxarm/fake_acornssl.o" 2>/dev/null &&
  "$HERE/vpufw_test.sh" "$O/vpufw" || bad=1
# ffegl_video's pictures read where the hardware decoder wrote them
# (ffegl_video_use_images: riscos-mesa's EGL_RISCOS_image_memory_yuv), with
# fake EGL and GL and a stand-in reelcore handing out 10 decoder blocks in turn
echo "== ffegl_yuv_test (the decoder's pictures as EGL images: one a block, bound for each picture, held until the GPU's fence)"
YCC="arm-linux-gnueabihf-gcc -O1 -g -marm -mno-unaligned-access -I$TOP/reelcore -I$TOP/ffegl -I$DEVKIT/include -I$S/include"
$YCC -c "$TOP/ffegl/ffegl_video.c" -o "$O/ffegl_video_yuv.o" &&
$YCC -c "$HERE/ffegl_yuv_test.c" -o "$O/ffegl_yuv_test.o" &&
arm-linux-gnueabihf-gcc -Wl,--wrap=av_gettime_relative -o "$O/ffegl_yuv_test" "$O/ffegl_yuv_test.o" "$O/ffegl_video_yuv.o" -L$S/lib -lavutil -lm -lpthread &&
  "$TOP/tests/qemu/aligntrap.sh" "$O/ffegl_yuv_test" 2>&1 | grep -v "refused as an EGL image" || bad=1
"$HERE/mesa/run.sh" || bad=1
exit $bad
