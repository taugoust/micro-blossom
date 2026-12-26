#!/usr/bin/env python3
"""Generate session-oncore.sh from session-mover/session.sh.

  make_session.py --mover-session SESSION_MOVER/session.sh --home SESSION_MOVER --out session-oncore.sh.new

The mover session is kept through the bind step (its artifacts, override, preflight, claim, shell, probe,
vFPGA partial, R5 load, bind, route). Its decode, latency and optional stages (from the "8. byte-exact"
header to the "step done" line) are replaced by stage 8-oncore, which runs:

  1. the bind gate: the bind receipt (receipts/bind.log) must show a bound, healthy, fault-free provider;
     it is copied into oncore/bind/;
  2. the smoke gate: a smoke batch (ONCORE_SMOKE_SHOTS, default 6: the golden cases) is decoded through
     the bench; its OCM probe must read back and its shots must be byte-exact (the parser fails it otherwise);
  3. the timed batches, only after the smoke gate passed.

The mover tail (summary and the EXIT trap in the head: route teardown, 652nng restore, hw_server kill,
claim release) is kept. HERE is pinned to the mover session directory; ONC_LIB defaults to the run
package's lib (the tools copied from src/cpu/r5-service/oncore).
"""

import argparse
import sys

STAGE = r'''# ================================================================== 8. on-core decode bench (oncore)
# Gates before any timing is read: (1) the bind receipt shows a bound, healthy, fault-free provider;
# (2) a smoke batch (ONCORE_SMOKE_SHOTS, default 6) reads its OCM probe back and decodes byte-exact; only
# then the timed batches run. Each batch: dow -data, control words, go = 1, poll; the firmware decodes
# every shot, times it with the PMU, and checks each correction CRC32 on the core. Nothing halts the core.
step 8-oncore
ONC=$RUN/oncore; mkdir -p "$ONC/batches" "$ONC/smoke" "$ONC/bind"
ONC_LIB=${ONC_LIB:-@LIB@}
[ "${R5_DEBUG:-0}" = 1 ] && [ -n "${R5_FW_OVERRIDE_DIR:-}" ] \
  || fail ONCORE "the bench firmware loads only through the DEBUG override (R5_DEBUG=1, R5_FW_OVERRIDE_DIR)"
ONC_FW=$R5_FW_OVERRIDE_DIR
ONC_SET=${ONCORE_SET:?ONCORE_SET: a set directory (shots.bin, expected-<variant>.bin, failures-<variant>.json)}
ONCORE_VARIANT=${ONCORE_VARIANT:?ONCORE_VARIANT: plain or offloading (selects the expected file of the set)}
[ -s "$ONC_SET/shots.bin" ] && [ -s "$ONC_SET/expected-$ONCORE_VARIANT.bin" ] || fail ONCORE "$ONC_SET has no shots.bin/expected-$ONCORE_VARIANT.bin"
ONC_MAP=$ONC_FW/firmware/r5.map
[ -s "$ONC_MAP" ] || fail ONCORE "bench firmware link map missing: $ONC_MAP"
read -r ONC_BENCH ONC_SHOTS < <("$PY" -I "$ONC_LIB/oncore_addrs.py" "$ONC_MAP") \
  || fail ONCORE "bench region not found in $ONC_MAP"
if [ "$DRY" = 0 ]; then
  BIND_LOG=$RUN/receipts/bind.log
  grep -q ' binding_state=1 ' "$BIND_LOG" 2>/dev/null && grep -q ' healthy=1 ' "$BIND_LOG" && grep -q ' fault=0 ' "$BIND_LOG" \
    || fail ONCORE "bind receipt is not a bound, healthy, fault-free provider (receipts/bind.log)"
  cp "$BIND_LOG" "$ONC/bind/bind.log"
  cp "$RUN/receipts/provider.json" "$ONC/bind/provider.json" 2>/dev/null || true
  result ONCORE_BIND PASS "bound, healthy, fault=0; receipt in oncore/bind/bind.log"
fi
"$PY" -I "$ONC_LIB/oncore_pack.py" batches --set "$ONC_SET" --variant "$ONCORE_VARIANT" --max-shots "${ONCORE_BATCH_SHOTS:-1024}" \
  --max-bytes 98304 --out "$ONC/batches" > "$ONC/pack.log" 2>&1 || fail ONCORE "batch packing failed (oncore/pack.log)"
"$PY" -I "$ONC_LIB/oncore_pack.py" smoke --set "$ONC_SET" --variant "$ONCORE_VARIANT" --shots "${ONCORE_SMOKE_SHOTS:-6}" --out "$ONC/smoke" \
  > "$ONC/smoke.pack.log" 2>&1 || fail ONCORE "smoke packing failed (oncore/smoke.pack.log)"
SMOKE_LIST=$("$PY" -I "$ONC_LIB/oncore_pack.py" tcllist --manifest "$ONC/smoke/manifest.json" --dir "$ONC/smoke") \
  || fail ONCORE "smoke manifest unreadable"
MAIN_LIST=$("$PY" -I "$ONC_LIB/oncore_pack.py" tcllist --manifest "$ONC/batches/manifest.json" --dir "$ONC/batches") \
  || fail ONCORE "batch manifest unreadable"
TOTAL_SHOTS=$("$PY" -I -c "import json,sys; print(json.load(open(sys.argv[1]))['total_shots'])" "$ONC/batches/manifest.json")
BATCH_COUNT=$(ls "$ONC/batches"/batch-*.bin | wc -l)
# ONCORE_LEVERS: decode levers, comma-separated (default 0, the production decode; 0,1 runs the bench lever in the
# same session, interleaved per batch). ONCORE_PROBE_VARIANTS: window attribute variants of the access probe,
# comma-separated (0,1,2,3), run after the smoke gate and before the timed batches; empty for none.
ONC_LEVERS=$(printf '%s' "${ONCORE_LEVERS:-0}" | tr ',' ' ')
ONC_PROBES=$(printf '%s' "${ONCORE_PROBE_VARIANTS:-}" | tr ',' ' ')
make_tcl() { # BATCH_LIST OUT [PROBES] [LEVERS]
  sed -e "s|@CHANNEL@|$BOARD_JTAG_CHANNEL|" -e "s|@BENCH@|$ONC_BENCH|" -e "s|@SHOTS@|$ONC_SHOTS|" \
      -e "s|@RESULT_WORDS@|8|" -e "s|@POLL_MS@|${ONCORE_POLL_MS:-0}|g" -e "s|@BATCHES@|$1|" \
      -e "s|@PROBES@|${3:-}|" -e "s|@LEVERS@|${4:-$ONC_LEVERS}|" \
      "$ONC_LIB/oncore-run.tcl.in" > "$2"
}
make_tcl "$SMOKE_LIST" "$ONC/smoke.tcl"
make_tcl "$MAIN_LIST" "$ONC/run.tcl"
make_tcl "" "$ONC/probe.tcl" "$ONC_PROBES" 0
if [ "$DRY" = 1 ]; then
  result ONCORE DRY "smoke gate (${ONCORE_SMOKE_SHOTS:-6} shots), then $TOTAL_SHOTS shots in $BATCH_COUNT batches (bench $ONC_BENCH, shots $ONC_SHOTS); oncore/smoke.tcl, oncore/run.tcl PLANNED"
  DECODE_OK=1; LATENCY_OK=1
else
  ONC_GATE=0
  hw "$TOOL_XSDB" "$ONC/smoke.tcl" > "$ONC/smoke.log" 2>&1 || fail ONCORE "xsdb smoke run failed (oncore/smoke.log)"
  if "$PY" -I "$ONC_LIB/oncore_parse.py" "$ONC/smoke.log" "$ONC/smoke/manifest.json" "$ONC/smoke.json" \
      --mhz "${ONCORE_MHZ:-737}" > "$ONC/smoke.parse.log" 2>&1; then
    ONC_GATE=1
    result ONCORE_SMOKE PASS "probe read back in the smoke batch; smoke shots byte-exact (oncore/smoke.json)"
  else
    result ONCORE_SMOKE FAIL "$(head -c 400 "$ONC/smoke.parse.log")"
  fi
  if [ "$ONC_GATE" = 1 ] && [ -n "$ONC_PROBES" ]; then
    hw "$TOOL_XSDB" "$ONC/probe.tcl" > "$ONC/probe.log" 2>&1 || fail ONCORE "xsdb probe run failed (oncore/probe.log)"
    if "$PY" -I "$ONC_LIB/oncore_probe.py" "$ONC/probe.log" "$ONC/probe.json" --mhz "${ONCORE_MHZ:-737}" \
        > "$ONC/probe.parse.log" 2>&1; then
      result ONCORE_PROBE PASS "access probe variants $ONC_PROBES; SCTLR restored (oncore/probe.json)"
    else
      result ONCORE_PROBE FAIL "$(head -c 400 "$ONC/probe.parse.log")"; ONC_GATE=0
    fi
  fi
  if [ "$ONC_GATE" = 1 ]; then
    hw "$TOOL_XSDB" "$ONC/run.tcl" > "$ONC/run.log" 2>&1 || fail ONCORE "xsdb batch run failed (oncore/run.log)"
    if "$PY" -I "$ONC_LIB/oncore_parse.py" "$ONC/run.log" "$ONC/batches/manifest.json" "$ONC/summary.json" \
        --mhz "${ONCORE_MHZ:-737}" > "$ONC/parse.log" 2>&1; then
      result ONCORE PASS "$TOTAL_SHOTS shots in $BATCH_COUNT batches, byte-exact and probe read back in every batch (oncore/summary.json)"
      DECODE_OK=1; LATENCY_OK=1
    else
      result ONCORE FAIL "$(head -c 400 "$ONC/parse.log")"; DECODE_OK=0; LATENCY_OK=0
    fi
  else
    DECODE_OK=0; LATENCY_OK=0
  fi
fi

'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mover-session", required=True)
    ap.add_argument("--home", required=True, help="the mover session directory (HERE)")
    ap.add_argument("--lib", required=True, help="the run package's lib (ONC_LIB default)")
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    src = open(args.mover_session).read().split("\n")

    def find(prefix):
        idx = [i for i, line in enumerate(src) if line.startswith(prefix)]
        if len(idx) != 1:
            sys.exit("expected one line starting with %r in %s" % (prefix, args.mover_session))
        return idx[0]

    i8 = find("# ================================================================== 8. byte-exact")
    iend = find("step done")
    head = src[:i8]
    tail = src[iend:]
    note = [
        "# session-oncore.sh.new: the on-core decode bench on the d9 mover images (rose only, after approval).",
        "# Generated by src/cpu/r5-service/oncore/make_session.py from session-mover/session.sh (through the bind",
        "# step), with the decode, latency and optional stages replaced by stage 8-oncore (bind gate, smoke gate,",
        "# timed batches). Use: ARTIFACTS_ENV=<mover env> R5_DEBUG=1 R5_DEBUG_HALT=0 R5_FW_OVERRIDE_DIR=<bench fw>",
        "# ONCORE_SET=<default-format set> session-oncore.sh.new [--dry-run] RUN_NAME",
        "# HERE is the mover session directory (its artifacts, lib and runs).",
    ]
    out_lines = [head[0]] + note + head[1:]
    text = "\n".join(out_lines) + "\n"
    text += STAGE.replace("@LIB@", args.lib)
    text += "\n".join(tail)
    # HERE: the script lives in the run package, so pin it to the mover session directory
    marker = 'HERE=$(cd "$(dirname "$0")" && pwd)\n'
    if text.count(marker) != 1:
        sys.exit("HERE line not found in the mover session head")
    text = text.replace(marker, "HERE=" + args.home + "   # mover session directory (artifacts, lib, runs)\n")
    # the mover's acceptance rule requires its decode and latency stages, which this session replaces:
    # for the bench, acceptance is the oncore gates (bind, smoke, timed batches) and the restore
    accept_old = ("grep -q '^ROUTE_CONFIG PASS' \"$RESULTS\" && grep -q '^DECODE PASS' \"$RESULTS\" \\\n"
                  "        && grep -Eq '^H2C_OVER_500 (PASS|INFO .* below the boundary, control only)' \"$RESULTS\" && grep -q '^R5_LATENCY_PHASE PASS' \"$RESULTS\" \\\n")
    accept_new = ("grep -q '^ROUTE_CONFIG PASS' \"$RESULTS\" && grep -q '^ONCORE_BIND PASS' \"$RESULTS\" \\\n"
                  "        && grep -q '^ONCORE_SMOKE PASS' \"$RESULTS\" && grep -q '^ONCORE PASS' \"$RESULTS\" \\\n")
    if text.count(accept_old) == 1:
        text = text.replace(accept_old, accept_new)
    else:
        sys.exit("acceptance condition of the mover session not found")
    # the DRY_RUN summary must not read as a bench result
    old = 'result DRY_RUN PASS "offline chain, decodes and latency phase through the stand-in passed; hardware commands in commands.txt ($(wc -l < "$COMMANDS") lines)"'
    if text.count(old) == 1:
        text = text.replace(old, 'result DRY_RUN PASS "offline chain passed; the on-core bench is PLANNED only (no stand-in decode); hardware commands in commands.txt ($(wc -l < "$COMMANDS") lines)"')
    with open(args.out, "w") as f:
        f.write(text)
    print("wrote", args.out)


if __name__ == "__main__":
    main()
