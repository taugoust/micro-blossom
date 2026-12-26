#!/usr/bin/env python3
"""Compare the per-syndrome decode records of the co-sim lever runs with lever 0's.

  compare-levers.py ROOT [--base DIR] LEVER_DIR...   (lever 0's records: ROOT/cosim-out, or ROOT/DIR with --base;
  each LEVER_DIR is a directory name under ROOT). The base must decode the same syndromes as the levers: with a Stim
  shot set, the production base run (cosim-out) has none of the shots, so the lever-0 run with the shots is the base.

A record is (defects, status, corrections). Every lever must have the same records as lever 0 for every syndrome; the
operation counts are reported (they are expected to differ for the levers that drop accesses). Exit 1 on any difference.
"""

import json
import os
import sys


def rows(directory):
    with open(os.path.join(directory, "decodes.jsonl")) as f:
        return [json.loads(line) for line in f]


def main():
    root = sys.argv[1]
    names = sys.argv[2:]
    base_dir = "cosim-out"
    if names[:1] == ["--base"]:
        base_dir, names = names[1], names[2:]
    base = rows(os.path.join(root, base_dir))
    ok = True
    for name in names:
        other = rows(os.path.join(root, name))
        if len(other) != len(base):
            print("%s: %d decodes, lever 0 has %d" % (name, len(other), len(base)))
            ok = False
            continue
        differ = [
            i
            for i, (a, b) in enumerate(zip(base, other))
            if (a["defects"], a["status"], a["corrections"]) != (b["defects"], b["status"], b["corrections"])
        ]
        base_ops = sum(a["operations"] for a in base)
        other_ops = sum(b["operations"] for b in other)
        print(
            "%s: decodes=%d identical=%d differ=%d operations lever0=%d lever=%d"
            % (name, len(other), len(other) - len(differ), len(differ), base_ops, other_ops)
        )
        if differ:
            print("  first differing syndrome index: %d" % differ[0])
            ok = False
    print("CO-SIM LEVER COMPARE " + ("PASS" if ok else "FAIL"))
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
