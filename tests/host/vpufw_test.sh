#!/bin/bash
# vpufw (!VPUFirmware) against a stand-in for NXP's firmware-imx-*.bin: a
# shell script with licence text, then a bzip2 tar holding COPYING,
# SCR.txt, firmware/vpu/vpu_fw_imx6q.bin and vpu_fw_imx6d.bin, other
# firmware to skip, and a member with a GNU long name. (NXP's own file
# can't be used: its licence.) Its names start ./ as NXP's do (the gzip
# one's don't). Its firmware is random bytes, so the
# firmware's sha256 is given (--fw-sha).
#   1. downloaded over http, accepted (--yes): the firmware, the licence,
#      SCR and a ReadMe installed, the firmware as in the archive;
#   2. not accepted ("no" typed): nothing installed;
#   3. "yes" typed: installed (the question read from stdin);
#   4. a firmware whose sha256 isn't the one expected: nothing installed;
#   5. a file with no archive in it: refused;
#   6. (VPUFW_GZ, a vpufw built with zlib) a gzip tar.
# Usage: vpufw_test.sh VPUFW [VPUFW_GZ]  (VPUFW: built for this host's qemu)
set -u
VPUFW=$1
VPUFW_GZ=${2:-}
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../.." && pwd)
T=$(mktemp -d)
trap 'kill $SRV 2>/dev/null; rm -rf "$T"' EXIT
bad=0
check() { if eval "$2"; then echo "  ok   $1"; else echo "  FAIL $1"; bad=1; fi; }
run() { "$TOP/tests/qemu/aligntrap.sh" "$VPUFW" "$@"; }

# the stand-in
P=$T/src/firmware-imx-8.11
mkdir -p "$P/firmware/vpu" "$P/firmware/hdmi" "$P/firmware/a-directory-with-a-name-long-enough-to-need-a-gnu-long-name-header-in-the-tar-archive"
printf 'TEST LICENCE: the stand-in for LA_OPT_NXP_Software_License\n' > "$P/COPYING"
printf 'NXP Software Content Register (stand-in)\n' > "$P/SCR.txt"
head -c 253952 /dev/urandom > "$P/firmware/vpu/vpu_fw_imx6q.bin"
head -c 253952 /dev/urandom > "$P/firmware/vpu/vpu_fw_imx6d.bin"
head -c 3000000 /dev/urandom > "$P/firmware/hdmi/big.bin"
echo x > "$P/firmware/a-directory-with-a-name-long-enough-to-need-a-gnu-long-name-header-in-the-tar-archive/file.bin"
FW_SHA=$(sha256sum "$P/firmware/vpu/vpu_fw_imx6q.bin" | cut -d' ' -f1)
script() { printf '#!/bin/sh\n# self-extractor stand-in\ncat <<EOT\nEND USER LICENCE TEXT ... BZh91AY no archive here\nEOT\ntail -n +9 "$0" | tar xj\nexit 0\n'; }
{ script; tar -C "$T/src" --format=gnu -cjf - .; } > "$T/fw.bin"     # (./firmware-imx-8.11/..., as NXP's)
{ script; tar -C "$T/src" --format=gnu -czf - firmware-imx-8.11; } > "$T/fwgz.bin"
{ script; head -c 100000 /dev/urandom; } > "$T/none.bin"

# 1. over http, accepted
mkdir -p "$T/www"
cp "$T/fw.bin" "$T/www/firmware-imx-8.11.bin"
PORT=$((20000 + RANDOM % 20000))
( cd "$T/www" && exec python3 -m http.server "$PORT" --bind 127.0.0.1 >/dev/null 2>&1 ) &
SRV=$!
for i in $(seq 50); do (echo > /dev/tcp/127.0.0.1/$PORT) 2>/dev/null && break; sleep 0.1; done
run --url "http://127.0.0.1:$PORT/firmware-imx-8.11.bin" --dest "$T/d1" --scrap "$T/s1" --fw-sha "$FW_SHA" --yes --no-view \
  > "$T/o1" 2>&1
r=$?
check "1. downloaded, accepted: exit 0" '[ $r = 0 ]'
check "1. vpu_fw_imx6q as in the archive" 'cmp -s "$T/d1/vpu_fw_imx6q" "$P/firmware/vpu/vpu_fw_imx6q.bin"'
check "1. vpu_fw_imx6d as in the archive" 'cmp -s "$T/d1/vpu_fw_imx6d" "$P/firmware/vpu/vpu_fw_imx6d.bin"'
check "1. the licence and SCR with it" 'cmp -s "$T/d1/Licence" "$P/COPYING" && cmp -s "$T/d1/SCR" "$P/SCR.txt"'
check "1. a ReadMe naming the firmware's sha256" 'grep -q "$FW_SHA" "$T/d1/ReadMe"'
check "1. ReelHWAccel\$CODAFirmware set" 'grep -q "ReelHWAccel\$CODAFirmware set to $T/d1/vpu_fw_imx6q" "$T/o1"'
check "1. the download removed once installed" '[ ! -e "$T/s1/firmware-imx" ]'
check "1. the bzip2 archive found after the script" 'grep -q "The archive: bzip2" "$T/o1"'

# 2. not accepted
echo no | run --bin "$T/fw.bin" --dest "$T/d2" --scrap "$T/s2" --fw-sha "$FW_SHA" --no-view > "$T/o2" 2>&1
r=$?
check "2. \"no\": exit 1, nothing installed" '[ $r = 1 ] && [ ! -e "$T/d2" ]'
check "2. the licence shown first" '[ -s "$T/s2/Licence" ] && grep -q "Do you accept" "$T/o2"'

# 3. "yes" typed
echo yes | run --bin "$T/fw.bin" --dest "$T/d3" --scrap "$T/s3" --fw-sha "$FW_SHA" --no-view > "$T/o3" 2>&1
r=$?
check "3. \"yes\": installed" '[ $r = 0 ] && cmp -s "$T/d3/vpu_fw_imx6q" "$P/firmware/vpu/vpu_fw_imx6q.bin"'
check "3. the given file kept" '[ -s "$T/fw.bin" ]'

# 4. not the firmware expected
run --bin "$T/fw.bin" --dest "$T/d4" --scrap "$T/s4" --yes --no-view > "$T/o4" 2>&1
r=$?
check "4. another sha256: exit 1, nothing installed" '[ $r = 1 ] && [ ! -e "$T/d4" ] && grep -q "isn.t the firmware" "$T/o4"'

# 5. no archive
run --bin "$T/none.bin" --dest "$T/d5" --scrap "$T/s5" --fw-sha "$FW_SHA" --yes --no-view > "$T/o5" 2>&1
r=$?
check "5. no archive: refused" '[ $r = 1 ] && [ ! -e "$T/d5" ] && grep -q "no firmware" "$T/o5"'

# 6. gzip
if [ -n "$VPUFW_GZ" ]; then
  "$TOP/tests/qemu/aligntrap.sh" "$VPUFW_GZ" --bin "$T/fwgz.bin" --dest "$T/d6" --scrap "$T/s6" --fw-sha "$FW_SHA" --yes \
    --no-view > "$T/o6" 2>&1
  r=$?
  check "6. a gzip tar" '[ $r = 0 ] && cmp -s "$T/d6/vpu_fw_imx6q" "$P/firmware/vpu/vpu_fw_imx6q.bin" && grep -q "The archive: gzip" "$T/o6"'
fi
[ $bad = 0 ] && echo "vpufw: all passed" || { echo "vpufw: FAILED"; for f in "$T"/o?; do echo "--- $f"; cat "$f"; done; }
exit $bad
