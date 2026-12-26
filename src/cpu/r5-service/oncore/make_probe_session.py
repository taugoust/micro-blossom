#!/usr/bin/env python3
"""Derive the probe and lever session from the bench session (session-oncore.sh.new).

  make_probe_session.py --base RUN_PACKAGE/session-oncore.sh.new --lib LIB_PROBE --out session-oncore-probe.sh.new

The derived session differs from the base in four places, and nothing else:
  1. ONC_LIB points to LIB_PROBE (the probe-capable tools: the handshake tcl, the lever-aware parser and pack,
     oncore_probe.py);
  2. the tcl templates take the lever and probe lists: ONCORE_LEVERS (comma-separated, default 0: the production
     decode; 0,1 runs lever 1 in the same session, interleaved per batch) and ONCORE_PROBE_VARIANTS (comma-separated
     0,1,2,3; empty: no probe). The smoke gate runs every lever;
  3. the access probe runs after the smoke gate, before the batches (oncore/probe.tcl, oncore/probe.json). Its result
     is recorded as ONCORE_PROBE PASS or FAIL and does NOT gate the batches: a probe failure leaves the lever batches
     to run (the base's ONC_GATE skip is not used for the probe);
  4. nothing else changes (bind gate, packing with --variant, parsers, teardown).
"""

import argparse
import subprocess
import sys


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
        help="the lever list when ONCORE_LEVERS is unset (1 for the plain bench: the high readout word first; 0 opts out)",
    )
    args = ap.parse_args()
    with open(args.base) as f:
        text = f.read()

    # 1. the tools
    text = replace_once(
        text,
        'ONC_LIB=${ONC_LIB:-/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/lib}',
        'ONC_LIB=${ONC_LIB:-%s}' % args.lib,
        "ONC_LIB default")

    # 2. the lever and probe lists in the tcl templates
    text = replace_once(
        text,
        'make_tcl() { # BATCH_LIST OUT\n'
        '  sed -e "s|@CHANNEL@|$BOARD_JTAG_CHANNEL|" -e "s|@BENCH@|$ONC_BENCH|" -e "s|@SHOTS@|$ONC_SHOTS|" \\\n'
        '      -e "s|@RESULT_WORDS@|8|" -e "s|@POLL_MS@|${ONCORE_POLL_MS:-0}|g" -e "s|@BATCHES@|$1|" \\\n'
        '      "$ONC_LIB/oncore-run.tcl.in" > "$2"\n'
        '}\n'
        'make_tcl "$SMOKE_LIST" "$ONC/smoke.tcl"\n'
        'make_tcl "$MAIN_LIST" "$ONC/run.tcl"\n',
        'ONC_LEVERS=$(printf \'%s\' "${ONCORE_LEVERS:-0}" | tr \',\' \' \')\n'
        'ONC_PROBES=$(printf \'%s\' "${ONCORE_PROBE_VARIANTS:-}" | tr \',\' \' \')\n'
        'make_tcl() { # BATCH_LIST OUT [PROBES] [LEVERS]\n'
        '  sed -e "s|@CHANNEL@|$BOARD_JTAG_CHANNEL|" -e "s|@BENCH@|$ONC_BENCH|" -e "s|@SHOTS@|$ONC_SHOTS|" \\\n'
        '      -e "s|@RESULT_WORDS@|8|" -e "s|@POLL_MS@|${ONCORE_POLL_MS:-0}|g" -e "s|@BATCHES@|$1|" \\\n'
        '      -e "s|@PROBES@|${3:-}|" -e "s|@LEVERS@|${4:-$ONC_LEVERS}|" \\\n'
        '      "$ONC_LIB/oncore-run.tcl.in" > "$2"\n'
        '}\n'
        'make_tcl "$SMOKE_LIST" "$ONC/smoke.tcl"\n'
        'make_tcl "$MAIN_LIST" "$ONC/run.tcl"\n'
        'make_tcl "" "$ONC/probe.tcl" "$ONC_PROBES" 0\n',
        "make_tcl")

    # 3. the probe stage, after the smoke gate and before the batches; it does not gate them
    text = replace_once(
        text,
        '  if [ "$ONC_GATE" = 1 ]; then\n'
        '    hw "$TOOL_XSDB" "$ONC/run.tcl" > "$ONC/run.log" 2>&1 || fail ONCORE "xsdb batch run failed (oncore/run.log)"\n',
        '  if [ "$ONC_GATE" = 1 ] && [ -n "$ONC_PROBES" ]; then\n'
        '    hw "$TOOL_XSDB" "$ONC/probe.tcl" > "$ONC/probe.log" 2>&1 \\\n'
        '      || result ONCORE_PROBE FAIL "xsdb probe run failed (oncore/probe.log)"\n'
        '    if [ -s "$ONC/probe.log" ] && "$PY" -I "$ONC_LIB/oncore_probe.py" "$ONC/probe.log" "$ONC/probe.json" \\\n'
        '        --mhz "${ONCORE_MHZ:-737}" > "$ONC/probe.parse.log" 2>&1; then\n'
        '      result ONCORE_PROBE PASS "access probe variants $ONC_PROBES; SCTLR restored (oncore/probe.json)"\n'
        '    else\n'
        '      result ONCORE_PROBE FAIL "$(head -c 400 "$ONC/probe.parse.log" 2>/dev/null)"\n'
        '    fi\n'
        '  fi\n'
        '  if [ "$ONC_GATE" = 1 ]; then\n'
        '    hw "$TOOL_XSDB" "$ONC/run.tcl" > "$ONC/run.log" 2>&1 || fail ONCORE "xsdb batch run failed (oncore/run.log)"\n',
        "probe stage")

    # the lever list when ONCORE_LEVERS is unset (the template default is the production decode, 0)
    text = replace_once(
        text,
        'ONC_LEVERS=$(printf \'%s\' "${ONCORE_LEVERS:-0}"',
        'ONC_LEVERS=$(printf \'%s\' "${ONCORE_LEVERS:-' + args.default_levers + '}"',
        "default levers")

    with open(args.out, "w") as f:
        f.write(text)
    subprocess.run(["bash", "-n", args.out], check=True)
    print("wrote", args.out)


if __name__ == "__main__":
    main()
