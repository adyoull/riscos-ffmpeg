#!/bin/bash
# FFmpeg 5.1.10 LTS for RISC OS (GCCSDK GCC 10.2, arm-riscos-gnueabihf):
# ffmpeg, ffprobe, ffplay (SDL2) and the static libraries, into $STAGE.
# Needs build/build-deps.sh first.
#
# Usage: build/build-ffmpeg.sh            configure (once) + build + install
#        RECONFIGURE=1 build/build-ffmpeg.sh
set -euo pipefail
source "$(dirname "$0")/env.sh"

D=ffmpeg-5.1.10
unpack $D ffmpeg-5.1.10.tar.xz
cd "$SRC/$D"
if [ ! -f .riscos-patched ]; then
  for p in "$TOP"/patches/ffmpeg/*.patch; do
    echo "patch: $(basename "$p")"
    patch -s -p1 < "$p"
  done
  # RISC OS traps unaligned accesses: make the NEON assembly safe
  # (tools/neon-align.py explains the rewrite).
  find libavcodec/arm libavutil/arm libswscale/arm libswresample/arm libavfilter/arm -name '*.S' -print0 |
    xargs -0 "$TOP/tools/neon-align-apply.sh" "$TOP/tools/neon-align-ffmpeg.allow"
  touch .riscos-patched
fi

if [ ! -f ffbuild/config.mak ] || [ -n "${RECONFIGURE:-}" ]; then
  # --target-os=linux: FFmpeg has no RISC OS target; "linux" only selects
  #   generic Unix code here (devices are off, and libavutil's ARM CPU
  #   detection is keyed on __linux__, which GCCSDK doesn't define, so the
  #   CPU features are the compile-time ones below).
  # --disable-fast-unaligned: RISC OS traps unaligned loads (alignment
  #   exceptions are on), so C code must not rely on them.
  # --disable-pic: static AIF programs; PIC code costs a register and GOT
  #   loads for every global.
  if [ -n "${LINUX_ARM_TEST:-}" ]; then
    # link maps: tests/qemu/ignore-ranges.py finds the C library in them
    # Linked dynamically against glibc: its string functions assume unaligned
    # access works, so tests/qemu traps alignment only inside the program.
    # AcornSSL is a RISC OS module: here a pass-through stand-in
    # (tests/host/fake_acornssl.c) is linked in, so the tests can run the
    # https code (patch 0018) against a plain HTTP server.
    ${CROSS}gcc $CPUFLAGS -O1 -I"$TOP/tests/host/fake" -c "$TOP/tests/host/fake_acornssl.c" -o "$SRC/fake_acornssl.o"
    VARIANT="--disable-sdl2 --disable-ffplay --disable-zlib --enable-riscos-acornssl --extra-libs=$SRC/fake_acornssl.o"
    EXTRA_TEST_CFLAGS="${EXTRA_TEST_CFLAGS:-} -I$TOP/tests/host/fake"
    OUTDEVS=
    LINK=-no-pie
  else
    VARIANT="--enable-zlib --enable-sdl2 --enable-ffplay --enable-riscos-egl --enable-riscos-acornssl"
    # h264_vchiq (patches 0021, 0027): H.264 decoded and encoded on the Pi's VideoCore through
    # riscos-reelhwaccel's vcdec, when its devkit is in third_party/reelhwaccel
    # (RHW= another place). Without it, FFmpeg is built as before.
    RHW=${RHW:-$TOP/third_party/reelhwaccel}
    if [ -f "$RHW/lib/libvcdec.a" ] && [ -f "$RHW/include/vcdec.h" ]; then
      cp "$RHW/include/vcdec.h" "$STAGE/include/" && cp "$RHW/lib/libvcdec.a" "$STAGE/lib/"
      [ -f "$RHW/include/vcenc.h" ] && cp "$RHW/include/vcenc.h" "$STAGE/include/"   # (0.2.12+: the encoder, patch 0027)
      VARIANT="$VARIANT --enable-vchiq"
    else
      echo "(no reelhwaccel devkit in $RHW: FFmpeg without h264_vchiq)"
      rm -f "$STAGE/include/vcdec.h" "$STAGE/include/vcenc.h" "$STAGE/lib/libvcdec.a"
    fi
    # hevc_hwdec (patch 0023): HEVC on the Pi 4's HEVC block through the
    # same devkit's hevcdec (devkit 0.2.3 and later)
    if [ -f "$RHW/lib/libhevcdec.a" ] && [ -f "$RHW/include/hwhevcdec.h" ]; then
      cp "$RHW/include/hwhevcdec.h" "$RHW/include/hevc_ctrls.h" "$STAGE/include/" &&
        cp "$RHW/lib/libhevcdec.a" "$STAGE/lib/"
      VARIANT="$VARIANT --enable-libhevcdec --enable-decoder=hevc_hwdec --enable-hwaccel=hevc_hwdec"
    else
      echo "(no hevcdec in $RHW: FFmpeg without hevc_hwdec)"
      rm -f "$STAGE/include/hwhevcdec.h" "$STAGE/include/hevc_ctrls.h" "$STAGE/lib/libhevcdec.a"
    fi
    # h264_reelhw (patch 0033): H.264 on whichever hardware decoder the
    # machine has (the Pi's VideoCore, the ARMX6's VPU) through the same
    # devkit's hwvideo (devkit 0.2.33 and later); it needs vcdec and hevcdec too
    if [ -f "$RHW/lib/libhwvideo.a" ] && [ -f "$RHW/include/hwvideo.h" ] &&
       [ -f "$STAGE/lib/libvcdec.a" ] && [ -f "$STAGE/lib/libhevcdec.a" ]; then
      cp "$RHW/include/hwvideo.h" "$STAGE/include/" && cp "$RHW/lib/libhwvideo.a" "$STAGE/lib/"
      VARIANT="$VARIANT --enable-reelhw"
    else
      echo "(no hwvideo in $RHW: FFmpeg without h264_reelhw)"
      rm -f "$STAGE/include/hwvideo.h" "$STAGE/lib/libhwvideo.a"
    fi
    OUTDEVS="--enable-outdev=egl"   # after --disable-outdevs
    LINK=-static
  fi
  ./configure \
    --enable-cross-compile --cross-prefix="$CROSS" --arch=arm --cpu=armv7-a \
    --target-os=linux --prefix="$STAGE" \
    --pkg-config=pkg-config --pkg-config-flags=--static \
    --extra-cflags="$CPUFLAGS -fstack-clash-protection $EXTRA_TEST_CFLAGS -I$STAGE/include" \
    --extra-ldflags="-L$STAGE/lib $LINK" \
    --enable-static --disable-shared --disable-pic \
    --enable-neon --enable-vfp --enable-armv5te --enable-armv6 --enable-armv6t2 \
    --disable-fast-unaligned --disable-runtime-cpudetect \
    --enable-gpl \
    --enable-pthreads --disable-w32threads --disable-os2threads \
    --enable-libx264 --enable-libmp3lame --enable-libopus --enable-libvorbis \
    --enable-libdav1d $VARIANT \
    --enable-network --disable-gnutls --disable-openssl \
    --disable-indevs --enable-indev=lavfi --disable-outdevs $OUTDEVS --disable-linux-perf \
    --disable-xlib --disable-libxcb --disable-vaapi --disable-vdpau \
    --disable-v4l2-m2m --disable-libdrm \
    --enable-ffmpeg --enable-ffprobe \
    --disable-doc --disable-htmlpages --disable-manpages --disable-podpages --disable-txtpages \
    --extra-version=riscos26 \
    > "$SRC/ffmpeg-configure.log"
  tail -n +1 "$SRC/ffmpeg-configure.log" | sed -n '1,200p' | grep -E "^(ARCH|big-endian|NEON|runtime|pthreads|External libraries:)" || true
fi

# a newer riscos-reelhwaccel devkit in third_party without reconfiguring:
# its headers and libraries put in the stage again (FFmpeg's dependency
# files then recompile what includes the headers) and the programs
# relinked (make doesn't know they use the libraries). Only those
# configure put there.
if [ -z "${LINUX_ARM_TEST:-}" ]; then
  RHW=${RHW:-$TOP/third_party/reelhwaccel}
  for f in include/vcdec.h include/vcenc.h include/hwhevcdec.h include/hevc_ctrls.h include/hwvideo.h \
           lib/libvcdec.a lib/libhevcdec.a lib/libhwvideo.a; do
    if [ -f "$STAGE/$f" ] && [ -f "$RHW/$f" ] && ! cmp -s "$RHW/$f" "$STAGE/$f"; then
      echo "(riscos-reelhwaccel's $f is newer than the stage's: copied, the programs relinked)"
      cp "$RHW/$f" "$STAGE/$f"
      rm -f ffmpeg_g ffprobe_g ffplay_g ffmpeg ffprobe ffplay
    fi
  done
fi

for c in NEON VFP ARMV6 FAST_UNALIGNED PTHREADS; do
  printf '%-16s %s\n' "HAVE_$c" "$(grep -E "^#define HAVE_$c " config.h | awk '{print $3}')"
done
# the version is the release, not the git commit of this repository
# (ffbuild/version.sh would otherwise use "git describe" of the tree above)
export revision=$(cat RELEASE)
make -j"$JOBS" >"$SRC/ffmpeg-make.log" 2>&1 || { tail -40 "$SRC/ffmpeg-make.log"; exit 1; }
make install >/dev/null
ls -la ffmpeg_g ffprobe_g ffplay_g 2>/dev/null || true
