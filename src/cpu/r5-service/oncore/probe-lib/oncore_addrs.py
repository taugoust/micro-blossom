#!/usr/bin/env python3
"""Print the on-core bench addresses of a firmware link map: the control block and the shot buffer.

  oncore_addrs.py FIRMWARE/analysis/r5.map  ->  "0xfffd5000 0xfffdd000"

The bench region starts at the first 4 KiB boundary after __correction_table_end (linker.ld), as in
service.c (oncore_base_address). The shot buffer is ONCORE_SHOT_OFFSET (0xc000) into the region.
"""

import re
import sys

SHOT_OFFSET = 0xC000


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    pattern = re.compile(r"^\s*(0x[0-9a-fA-F]+)\s+__correction_table_end = \.")
    with open(sys.argv[1]) as f:
        for line in f:
            m = pattern.match(line)
            if m:
                base = (int(m.group(1), 16) + 0xFFF) & ~0xFFF
                print("0x%x 0x%x" % (base, base + SHOT_OFFSET))
                return
    sys.exit("__correction_table_end not in %s" % sys.argv[1])


if __name__ == "__main__":
    main()
