#!/usr/bin/env python3
"""Derive the probe and lever session from the bench session (session-oncore.sh.new).

  make_probe_session.py --base BASE/session-oncore.sh.new --lib LIB --out OUT [--default-levers 1]

BASE is make_session.py's output for the merged bench tools. That base already runs the lever list
(ONCORE_LEVERS) and the probe list (ONCORE_PROBE_VARIANTS) through its tcl templates (@LEVERS@, @PROBES@), and
it has the probe stage after the smoke gate. The derived session differs from the base in three places, and
nothing else:
  1. ONC_LIB points to LIB (the probe-capable tools: lib-probe/);
  2. the lever list, when ONCORE_LEVERS is unset, is --default-levers (default 1: the high readout word first for
     the plain bench; 0 opts out to the production decode);
  3. the probe stage does NOT gate the batches: a probe failure is recorded as ONCORE_PROBE FAIL and the lever
     batches still run. In the base, a probe failure sets ONC_GATE=0 (no batches), and an xsdb failure of the
     probe run stops the session.

A base without the probe list (@PROBES@) is refused: it predates the lever and probe plumbing, so regenerate it
with make_session.py first. Each replacement must match exactly once; the script stops otherwise.
"""

import argparse
import re
import subprocess
import sys

PROBE_FAIL_GATE = 'result ONCORE_PROBE FAIL "$(head -c 400 "$ONC/probe.parse.log")"; ONC_GATE=0'
PROBE_FAIL_NOGATE = 'result ONCORE_PROBE FAIL "$(head -c 400 "$ONC/probe.parse.log")"'
PROBE_XSDB_HARD = 'hw "$TOOL_XSDB" "$ONC/probe.tcl" > "$ONC/probe.log" 2>&1 || fail ONCORE "xsdb probe run failed (oncore/probe.log)"'
PROBE_XSDB_SOFT = 'hw "$TOOL_XSDB" "$ONC/probe.tcl" > "$ONC/probe.log" 2>&1 || result ONCORE_PROBE FAIL "xsdb probe run failed (oncore/probe.log)"'
LIB_LINE = re.compile(r"^ONC_LIB=\$\{ONC_LIB:-[^}\n]*\}$", re.M)
LEVERS_LINE = 'ONC_LEVERS=$(printf \'%s\' "${ONCORE_LEVERS:-0}"'


def replace_once(text, old, new, label):
    count = text.count(old)
    if count != 1:
        sys.exit("%s: expected one match in the base session, found %d" % (label, count))
    return text.replace(old, new)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base", required=True)
    ap.add_argument("--lib", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument(
        "--default-levers",
        default="1",
        help="the lever list when ONCORE_LEVERS is unset (1 for the plain bench; 0 opts out)",
    )
    args = ap.parse_args()
    with open(args.base) as f:
        text = f.read()

    if "@PROBES@" not in text and 's|@PROBES@|' not in text:
        sys.exit("base has no probe list: regenerate it with make_session.py from the merged tools")

    # 1. the tools
    text, n = LIB_LINE.subn("ONC_LIB=${ONC_LIB:-%s}" % args.lib, text)
    if n != 1:
        sys.exit("ONC_LIB default: expected one match in the base session, found %d" % n)

    # 2. the lever list when unset
    text = replace_once(
        text,
        LEVERS_LINE,
        LEVERS_LINE.replace("${ONCORE_LEVERS:-0}", "${ONCORE_LEVERS:-%s}" % args.default_levers),
        "default levers")

    # 3. the probe stage does not gate the batches
    if PROBE_FAIL_GATE in text:
        text = replace_once(text, PROBE_FAIL_GATE, PROBE_FAIL_NOGATE, "probe gate")
        text = replace_once(text, PROBE_XSDB_HARD, PROBE_XSDB_SOFT, "probe xsdb")
    elif PROBE_FAIL_NOGATE not in text:
        sys.exit("probe stage not found in the base session")

    with open(args.out, "w") as f:
        f.write(text)
    subprocess.run(["bash", "-n", args.out], check=True)
    print("wrote", args.out)


if __name__ == "__main__":
    main()
