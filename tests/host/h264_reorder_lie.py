#!/usr/bin/env python3
"""h264_reorder_lie.py IN OUT: IN (an MKV or raw H.264 made by x264 with
bframes=3:ref=4, so num_reorder_frames 2 and max_dec_frame_buffering 4 end
its SPS) with num_reorder_frames set to 1 in every SPS: a stream that says
it reorders fewer pictures than it does."""
import re
import sys

data = bytearray(open(sys.argv[1], "rb").read())
found = 0
for m in re.finditer(rb"\x67\x64\x00", bytes(data)):          # an SPS, High profile
    for end in range(m.start() + 12, m.start() + 48):
        bits = "".join(f"{b:08b}" for b in data[m.start():end])
        tail = bits.rstrip("0")
        if len(bits) - len(tail) < 8 and tail.endswith("011" + "00101" + "1"):   # ue(2), ue(4), the stop bit
            at = len(tail) - 9
            bits = bits[:at] + "010" + bits[at + 3:]            # ue(1): as long
            data[m.start():end] = bytes(int(bits[i:i + 8], 2) for i in range(0, len(bits), 8))
            found += 1
            break
if not found:
    sys.exit("h264_reorder_lie.py: no such SPS")
open(sys.argv[2], "wb").write(data)
