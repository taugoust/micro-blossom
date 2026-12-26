#!/usr/bin/env python3
"""A72 side of the on-core comparison: the same columns as oncore_parse.py, from an A72 decode log.

  a72_compare.py DECODE.log SET_DIR OUT.json [--separate SHOT:LABEL ...]

--separate labels a shot whose result is shown apart from the columns (default: the offloading R5 refusal, shot
11233 of p5e-3, labelled a72_reference_only: the A72 decode of it is reported, but it is excluded from the
percentiles and counts, as the R5 bench excludes its refused decode).

DECODE.log is the output of `microblossom-a72 ... decode cases.defects` (mb-run; use --repeat 1 for a set of
50,000 shots: the first pass prints one A72_CASE line per shot, which is the one sample per shot the R5 bench
has). SET_DIR is the Stim set (its expected.txt holds the A72 reference weights, for the check).

Per shot (A72_CASE): decode_ticks (the A72 headline: first add_defect to the matching readout; for an
offloading accelerator it includes the pre-match completion), ticks in the counter (CNTVCT; counter_hz from the
A72_LATENCY line, else 100 MHz), and the 32-bit MMIO accesses (reads + writes) of the decode, which include the
reset (src/cpu/a72/src/decode.rs, counts.reset). An empty shot has defects=-.

Columns (as oncore_parse.py): all shots, non-empty shots, empty fraction. The A72 prints no per-phase
timers, so the per-phase columns are not available from the A72 side (only the decode span and the accesses).
Accesses are 32-bit accesses: a 64-bit register op on the R5 is two 32-bit accesses on the A72 (reads); the
report shows both.
"""

import argparse
import json
import math
import re
import sys

DEFAULT_SEPARATE = ["11233:R5 offloading status 4 (refused decode); A72 label a72_reference_only"]


def percentile(sorted_values, percent):
    if not sorted_values:
        return 0
    rank = max(1, math.ceil(percent * len(sorted_values) / 100))
    return sorted_values[rank - 1]


def fields_of(line):
    return dict(re.findall(r"(\w+)=([^\s]+)", line))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("set_dir")
    ap.add_argument("out")
    ap.add_argument("--separate", action="append", default=None, help="SHOT:LABEL, repeatable")
    args = ap.parse_args()
    separate = {}
    for item in (args.separate if args.separate is not None else DEFAULT_SEPARATE):
        shot, label = item.split(":", 1)
        separate[int(shot)] = label

    counter_hz = 100_000_000
    cases = []
    hardware = None
    summary = None
    with open(args.log) as f:
        for line in f:
            if line.startswith("A72_LATENCY") and "phase=decode " in line + " ":
                m = re.search(r"counter_hz=(\d+)", line)
                if m:
                    counter_hz = int(m.group(1))
            elif line.startswith("A72_HARDWARE"):
                hardware = line.strip()
            elif line.startswith("A72_SUMMARY"):
                summary = line.strip()
            elif line.startswith("A72_CASE "):
                fl = fields_of(line)
                cases.append({
                    "index": int(fl["index"]),
                    "empty": fl.get("defects") == "-",
                    "ticks": int(fl["decode_ticks"]),
                    "reads": int(fl["reads"]),
                    "writes": int(fl["writes"]),
                    "defects": fl.get("defects"),
                    "matching": fl.get("matching"),
                })
    if not cases:
        sys.exit("no A72_CASE lines in %s" % args.log)
    # the set's cases, in order: check the count and the empty shots against the set
    with open(args.set_dir + "/cases.defects", "rb") as f:
        import struct
        data = f.read()
    words = struct.unpack_from("<%dI" % (len(data) // 4), data, 0)
    shots = sum(1 for w in words if w == 0xFFFFFFFF)
    empty_set = 0
    run = 0
    for w in words:
        if w == 0xFFFFFFFF:
            if run == 0:
                empty_set += 1
            run = 0
        else:
            run += 1
    errors = []
    if len(cases) != shots:
        errors.append("A72 printed %d A72_CASE lines, the set has %d shots" % (len(cases), shots))
    empty_log = sum(1 for c in cases if c["empty"])  # all shots, before the separated ones are removed
    if empty_log != empty_set:
        errors.append("A72 empty shots %d, set %d" % (empty_log, empty_set))

    def group(rows):
        ticks = sorted(r["ticks"] * 1e9 / counter_hz for r in rows)
        ops = sorted(r["reads"] + r["writes"] for r in rows)
        reads = sorted(r["reads"] for r in rows)
        writes = sorted(r["writes"] for r in rows)
        return {
            "shots": len(rows),
            "decode_span_ns": {"p50": round(percentile(ticks, 50)), "p99": round(percentile(ticks, 99)),
                               "max": round(ticks[-1]) if ticks else 0},
            "accesses_per_decode": {
                "32bit_total_p50": percentile(ops, 50),
                "32bit_total_mean": round(sum(ops) / len(ops), 3) if ops else 0,
                "32bit_total_p99": percentile(ops, 99),
                "32bit_total_max": ops[-1] if ops else 0,
                "reads_p50": percentile(reads, 50),
                "reads_mean": round(sum(reads) / len(reads), 3) if reads else 0,
                "writes_p50": percentile(writes, 50),
                "writes_mean": round(sum(writes) / len(writes), 3) if writes else 0,
            },
        }

    separated = [c for c in cases if c["index"] in separate]
    cases = [c for c in cases if c["index"] not in separate]
    nonempty = [c for c in cases if not c["empty"]]
    out = {
        "source": args.log,
        "counter_hz": counter_hz,
        "hardware": hardware,
        "summary": summary,
        "ok": not errors,
        "errors": errors,
        "columns": {"all": group(cases), "nonempty": group(nonempty)},
        "empty": {"shots": empty_log, "fraction": round(empty_log / len(cases), 6)},
        "phase_columns": "not available: the A72 prints the decode span and the accesses only",
        "separate": [{"shot": c["index"], "label": separate[c["index"]], "decode_span_ns": round(c["ticks"] * 1e9 / counter_hz),
                      "reads": c["reads"], "writes": c["writes"], "empty": c["empty"]} for c in separated],
    }
    with open(args.out, "w") as f:
        json.dump(out, f, indent=1)
    for g in ("all", "nonempty"):
        d = out["columns"][g]
        a = d["accesses_per_decode"]
        print("[%s] n=%d decode span p50=%d p99=%d max=%d ns; accesses (32-bit) p50=%d mean=%.3f"
              % (g, d["shots"], d["decode_span_ns"]["p50"], d["decode_span_ns"]["p99"],
                 d["decode_span_ns"]["max"], a["32bit_total_p50"], a["32bit_total_mean"]))
    print("empty fraction %.4f (%d shots)" % (out["empty"]["fraction"], empty_log))
    for c in out["separate"]:
        print("separate: shot %d (%s): decode span %d ns, accesses reads=%d writes=%d (not in the columns)"
              % (c["shot"], c["label"], c["decode_span_ns"], c["reads"], c["writes"]))
    for e in errors:
        print("ERROR " + e)
    sys.exit(1 if errors else 0)


if __name__ == "__main__":
    main()
