#!/bin/sh
# check-unixlib.sh ELF... - the toolchain's library is riscos-crossdev 1.19's
# UnixLib 5.0.3.17, and
# each program was linked with UnixLib 5.0.1 or later (the thread timer that can run from the PThreadTicker module), and
# a program with FFmpeg's file protocol with UnixLib 5.0.2's files over
# 2GB: its libavformat built against 5.0.2's headers calls
# __unixlib_fstat64 (the 64-bit st_size), not the old fstat64.
#
# UnixLib 5.0.3.1's start-up code claims a 640-byte pthread block in the RMA
# (the ticker code and its counters; 5.0.1 to 5.0.3.1-rc9 claimed 472, the
# Warzone toolchain's earlier UnixLib 248, GCCSDK's own 120). A program linked with the wrong
# library would still run, but without the fixes the apps' !Run files load
# PThreadTicker for. Same test as riscos-unixlib's tools/check-lib.sh:
# the "mov r3, #<size>" before OS_Module 6 in no_dynamic_area.
# Run by build/package.sh on every program it packages.
CROSS=${CROSS:-/root/gccsdk/env/bin/arm-riscos-gnueabihf-}
EXPECTED=${EXPECTED:-640}
bad=0
# UnixLib's fixes can't be told from 5.0.3.1 by a program's symbols, so
# check the library the programs were just linked with is the one wanted:
# riscos-crossdev toolchain 1.19's, UnixLib 5.0.3.17 (the same code as
# riscos-unixlib's v5.0.3.17 release). The container image the GitHub
# workflows build in has it. 5.0.3.17 over 5.0.3.15: pthread_join can't
# wait for ever, zeroed mutexes lock, registers kept after a caught fault,
# poll on MWC's cores keeps time. 5.0.3.15 over 5.0.3.14: threads on one core
# take turns, MWC's thread priorities, lrint, rint and asprintf put right.
# 5.0.3.13/14 over 5.0.3.12: threads on
# Multicore's MWC worker cores (pthread_mwc_default_np,
# pthread_attr_setmwc_np), reads in one SWI, the clock clamp, key
# destructors. (5.0.3.12 was riscos25's: __thread one per thread, no
# deaths when memcpy or setjmp first touch a stack page.)
# A test build on another toolchain (riscos-crossdev 1.15-mwcN, a UnixLib
# release candidate) names its library's sha256 in UNIXLIB_SHA256.
RELEASE_SHA256=9549eab2afc4dec2d3b189131134032f6fa5a3d9310fd260f79a752b6008111a
UNIXLIB_SHA256=${UNIXLIB_SHA256:-$RELEASE_SHA256}
if [ "$UNIXLIB_SHA256" = "$RELEASE_SHA256" ]; then
  WANT="riscos-crossdev 1.19's libunixlib.a, UnixLib 5.0.3.17"
else
  WANT="the libunixlib.a UNIXLIB_SHA256 names"
fi
LIB=$(${CROSS}gcc -print-file-name=libunixlib.a 2>/dev/null)
if [ -f "$LIB" ] && [ "$(sha256sum "$LIB" | cut -d' ' -f1)" != "$UNIXLIB_SHA256" ]; then
  echo "$LIB: not $WANT (sha256 $(printf %.8s "$UNIXLIB_SHA256")...)" >&2; bad=1
elif [ -f "$LIB" ]; then
  echo "  the toolchain's libunixlib.a: $WANT (sha256 $(printf %.8s "$UNIXLIB_SHA256")...)"
fi
for f in "$@"; do
  if ! ${CROSS}nm "$f" 2>/dev/null | grep -q ' __pthread_call_every_code$'; then
    echo "$f: not linked with a UnixLib that has the ticker fix" >&2; bad=1; continue
  fi
  size=$(${CROSS}objdump -d "$f" | awk '/<no_dynamic_area>:$/{p=1;next} p&&/^$/{exit}
    p&&/mov\tr3, #/{s=$0} p&&/svc\t0x0002001e/{sub(/.*#/,"",s); sub(/[ \t;].*/,"",s); print s; exit}')
  syms=$(${CROSS}nm "$f" 2>/dev/null)
  if echo "$syms" | grep -q ' ff_file_protocol$' && ! echo "$syms" | grep -q ' __unixlib_fstat64$'; then
    echo "$f: FFmpeg's file protocol without UnixLib 5.0.2's large files: rebuild libavformat against 5.0.2" >&2; bad=1; continue
  fi
  if [ "$size" = "$EXPECTED" ]; then
    echo "  $(basename "$f"): UnixLib 5.0.3.x (the $EXPECTED-byte pthread block$(echo "$syms" | grep -q ' __unixlib_fstat64$' && echo ', files over 2GB'))"
  else
    echo "$f: claims a ${size:-?}-byte pthread block, not $EXPECTED: relink with UnixLib 5.0.3.12" >&2; bad=1
  fi
done
exit $bad
