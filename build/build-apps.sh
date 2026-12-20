#!/bin/bash
# The player core, its EGL layer, and the programs on them. Needs
# build-deps.sh (with egl) and build-ffmpeg.sh.
#   reelcore (reelcore/): the player core, no EGL
#     -> $STAGE/lib/libreelcore.a, $STAGE/include/reelcore.h
#   ffegl (ffegl/): reelcore's pictures into EGL surfaces and GL textures
#     -> $STAGE/lib/libffegl.a, $STAGE/include/ffegl.h
#   $STAGE/bin/reel      !Reel: reelcore only, no Mesa
#   $STAGE/bin/reelegl   !ReelEGL: reelcore + ffegl (surfaces, and OpenGL ES 2 for GPU
#                        presentation), a mixed program: EGL and OpenGL from !MesaLibs
#   $STAGE/bin/videowin, videocube   the EGL examples: reelcore + ffegl
#   $STAGE/bin/fffront   !FFmpeg5's icon bar front end (!RunImage)
#   $STAGE/bin/vpufw     !VPUFirmware: NXP's i.MX6 VPU firmware fetched, its licence accepted
set -euo pipefail
source "$(dirname "$0")/env.sh"
O=$SRC/apps
mkdir -p "$O" "$STAGE/bin"
CC="${CROSS}gcc $CFLAGS_RO -D_FILE_OFFSET_BITS=64 -Wall -I$TOP/reelcore -I$TOP/ffegl -I$STAGE/include -I$STAGE/include/SDL2"
VC=$([ -f "$STAGE/lib/libhwvideo.a" ] && echo -lhwvideo || true)   # h264_reelhw (before the two it uses)
VC="$VC $([ -f "$STAGE/lib/libvcdec.a" ] && echo -lvcdec || true)"   # h264_vchiq (build-ffmpeg.sh)
VC="$VC $([ -f "$STAGE/lib/libhevcdec.a" ] && echo -lhevcdec || true)"   # hevc_hwdec
FF="-lavfilter -lpostproc -lavformat -lavcodec $VC -lswresample -lswscale -lavutil \
  -ldav1d -lx264 -lmp3lame -lopus -lvorbisenc -lvorbis -logg -lz -lSDL2"

# the libraries
# the HEVC block's frames converted when shown (devkit 0.2.8 and later)
HB=$([ -f "$STAGE/lib/libhevcdec.a" ] && grep -q hevcdec_frame_to_i420_half "$STAGE/include/hwhevcdec.h" && echo -DREELCORE_HEVCDEC || true)
# h264_vchiq's decoders closed on a crash (reelcore_hw_close_all; devkit 0.2.16 and later)
HB="$HB $([ -f "$STAGE/lib/libvcdec.a" ] && grep -q vcdec_close_all "$STAGE/include/vcdec.h" && echo -DREELCORE_VCDEC || true)"
# h264_reelhw's decoders closed on a crash too (hwvideo_close_all)
HB="$HB $([ -f "$STAGE/lib/libhwvideo.a" ] && echo -DREELCORE_HWVIDEO || true)"
$CC $HB -c "$TOP/reelcore/reelcore.c" -o "$O/reelcore.o"
$CC -c "$TOP/ffegl/ffegl.c" -o "$O/ffegl.o"
$CC -DFFEGL_NO_TEXTURE -c "$TOP/ffegl/ffegl.c" -o "$O/ffegl_notex.o"
$CC -I$DEVKIT/include -c "$TOP/ffegl/ffegl_video.c" -o "$O/ffegl_video.o"
rm -f "$STAGE/lib/libreelcore.a" "$STAGE/lib/libffegl.a"
${CROSS}ar rcs "$STAGE/lib/libreelcore.a" "$O/reelcore.o"
${CROSS}ar rcs "$STAGE/lib/libffegl.a" "$O/ffegl.o" "$O/ffegl_video.o"
cp "$TOP/reelcore/reelcore.h" "$TOP/ffegl/ffegl.h" "$STAGE/include/"

# the EGL examples
$CC -o "$STAGE/bin/videowin"  "$TOP/ffegl/examples/videowin.c"  -static \
  -L$STAGE/lib -lffegl -lreelcore $FF -lEGL -lOSMesa -lstdc++ -lm
$CC -o "$STAGE/bin/videocube" "$TOP/ffegl/examples/videocube.c" -static \
  -L$STAGE/lib -lffegl -lreelcore $FF -lglut -lGLU -lEGL -lOSMesa -lstdc++ -lm

# !Reel, the video player (player/reel.c): reelcore alone, no EGL, no Mesa
$CC -o "$STAGE/bin/reel" "$TOP/player/reel.c" "$TOP/player/sources.c" "$O/reelcore.o" -static \
  -L$STAGE/lib $FF -lm

# !ReelEGL: the same player drawing through riscos-mesa's EGL (ffegl's
# surfaces, and ffegl_video's OpenGL ES 2 for GPU presentation). A mixed
# program (riscos-mesa's docs/porting/mixed.md): UnixLib, FFmpeg and SDL
# (sound) linked in, EGL, OpenGL and the GPU library loaded from !MesaLibs
# (so its GPU driver is !MesaLibs's: RISC3D decides whether it's used).
# The devkit's shared libraries are found first (the stage has static
# copies of EGL and OpenGL for FFmpeg's egl output); SDL (sound) and zlib
# are the stage's own, static, by name.
STUBS=$(${CROSS}gcc -print-file-name=mixed-stubs)
FF_STATIC=${FF/-lz/$STAGE/lib/libz.a}
FF_STATIC=${FF_STATIC/-lSDL2/$STAGE/lib/libSDL2.a}
$CC -DREEL_EGL -I$DEVKIT/include -o "$STAGE/bin/reelegl" "$TOP/player/reel.c" "$TOP/player/sources.c" \
  "$O/ffegl_notex.o" "$O/ffegl_video.o" "$O/reelcore.o" \
  -rdynamic -Wl,-rpath-link=$STUBS -L$DEVKIT/lib/shared -L$STAGE/lib $FF_STATIC -lEGL -lOSMesa -lMesaGPU -lm

# !VPUFirmware's vpufw (vpufw/vpufw.c, its desktop window vpufw_wimp.c):
# NXP's i.MX6 VPU firmware fetched (FFmpeg's https) and unpacked (bzip2,
# third_party/bzip2; zlib) once its licence is accepted
# (FFmpeg's protocols.c again, with vpufw's list of protocols: https and
# what it uses, so the rest of FFmpeg isn't linked in)
BZ2="$TOP/third_party/bzip2"
$CC -I"$TOP/vpufw" -I"$SRC/ffmpeg-5.1.10" -c "$SRC/ffmpeg-5.1.10/libavformat/protocols.c" -o "$O/vpufw_protocols.o"
$CC -I"$BZ2" -o "$STAGE/bin/vpufw" "$TOP/vpufw/vpufw.c" "$TOP/vpufw/vpufw_wimp.c" "$O/vpufw_protocols.o" "$BZ2/blocksort.c" "$BZ2/bzlib.c" \
  "$BZ2/compress.c" "$BZ2/crctable.c" "$BZ2/decompress.c" "$BZ2/huffman.c" "$BZ2/randtable.c" -static -L$STAGE/lib \
  -lavformat -lavcodec -lswresample -lavutil -lz -lm

# !FFmpeg5's icon bar front end (frontend/fffront.c)
$CC -o "$STAGE/bin/fffront" "$TOP/frontend/fffront.c" "$TOP/frontend/convert.c" -static
ls -la "$STAGE/lib/libreelcore.a" "$STAGE/lib/libffegl.a" "$STAGE/bin/"
