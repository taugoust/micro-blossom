#!/usr/bin/env python3
"""Parse an on-core bench run (one BATCH line per batch, from oncore-run.tcl).

  oncore_parse.py RUN.log MANIFEST.json OUT.json [--mhz 737]

Per batch, the run fails if: the batch is missing or returned the wrong number of shots, its state is not
done (2), its probe word did not read back (OCM write check), its result words are short, or the firmware
counted a mismatch (CRC of a correction) or a non-OK decode status. A failing batch is named by index.

Statistics over all decodes (nearest rank, as the A72 bench):
  per phase: p50, p99, max in PMU cycles and at --mhz;
  ops: accelerator operations per decode (64-bit window reads and writes), p50, mean, p99, max.
The headline phase is headline_solve_readout_prematch (the A72-matching span, README section 1).
"""

import argparse
import json
import math
import re
import sys

PHASES = [
    ("pre", ["pre"]),
    ("solve", ["solve"]),
    ("readout", ["readout"]),
    ("prematch", ["prematch"]),
    ("materialize", ["materialize"]),
    ("reset", ["reset"]),
    ("total", ["total"]),
    ("headline_solve_readout_prematch", ["solve", "readout", "prematch"]),
    ("matching_solve_readout", ["solve", "readout"]),
    ("decode_plus_reset", ["solve", "readout", "prematch", "materialize", "reset"]),
]

# words per shot, in the order the firmware writes them (service.c, ONCORE_R_*)
WORD_FIELDS = ["pre", "solve", "readout", "prematch", "materialize", "reset", "total", "ops"]


def percentile(sorted_values, percent):
    if not sorted_values:
        return 0
    rank = max(1, math.ceil(percent * len(sorted_values) / 100))
    return sorted_values[rank - 1]


def parse_batch_line(line):
    fields = dict(re.findall(r"(\w+)=([^\s]+)", line))
    words = [int(v) for v in fields["words"].split(",")] if fields.get("words") else []
    return fields, words


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("manifest")
    ap.add_argument("out")
    ap.add_argument("--mhz", type=float, default=737.0)
    args = ap.parse_args()

    with open(args.manifest) as f:
        manifest = json.load(f)
    specs = {i: b for i, b in enumerate(manifest["batches"])}
    errors = []
    rows = []
    seen = set()
    shots_total = 0
    with open(args.log) as f:
        lines = [line for line in f if line.startswith("BATCH ")]
    for line in lines:
        index = int(line.split()[1])
        fields, words = parse_batch_line(line)
        spec = specs.get(index)
        if spec is None:
            errors.append("batch %d is not in the manifest" % index)
            continue
        seen.add(index)
        shots = int(fields.get("shots", "0"))
        probe = int(fields.get("probe", "-1"))
        probe_back = int(fields.get("probe_back", "-2"))
        problems = []
        if shots != spec["shots"]:
            problems.append("returned %d shots, manifest %d" % (shots, spec["shots"]))
        if fields.get("state") != "2":
            problems.append("state %s, not done" % fields.get("state"))
        if probe != probe_back:
            problems.append("probe word did not read back (wrote %#x, read %#x): OCM write check failed"
                            % (probe, probe_back & 0xFFFFFFFF))
        mismatches = int(fields.get("mismatches", "-1"))
        status_failures = int(fields.get("status_failures", "-1"))
        if mismatches != 0:
            problems.append("%d shots differ from the expected correction CRC (first %s)"
                            % (mismatches, fields.get("first_bad")))
        if status_failures != 0:
            problems.append("%d shots returned a non-OK decode status" % status_failures)
        if len(words) != shots * len(WORD_FIELDS):
            problems.append("%d result words, expected %d" % (len(words), shots * len(WORD_FIELDS)))
        if problems:
            errors.append("batch %d: %s" % (index, "; ".join(problems)))
            continue
        shots_total += shots
        for k in range(shots):
            rec = dict(zip(WORD_FIELDS, words[k * len(WORD_FIELDS):(k + 1) * len(WORD_FIELDS)]))
            rec["batch"] = index
            rec["shot"] = spec["first_shot"] + k
            rows.append(rec)

    missing = sorted(set(specs) - seen)
    if missing:
        errors.append("batches not in the log: %s" % missing)
    if shots_total != manifest["total_shots"] and not errors:
        errors.append("decoded %d shots of %d" % (shots_total, manifest["total_shots"]))

    stats = {}
    for name, parts in PHASES:
        values = sorted(sum(r[p] for p in parts) for r in rows)
        stats[name] = {
            "samples": len(values),
            "p50_cycles": percentile(values, 50),
            "p99_cycles": percentile(values, 99),
            "max_cycles": values[-1] if values else 0,
            "p50_ns": round(percentile(values, 50) * 1000.0 / args.mhz),
            "p99_ns": round(percentile(values, 99) * 1000.0 / args.mhz),
            "max_ns": round((values[-1] if values else 0) * 1000.0 / args.mhz),
        }
    ops = sorted(r["ops"] for r in rows)
    ops_stats = {
        "samples": len(ops),
        "p50": percentile(ops, 50),
        "mean": round(sum(ops) / len(ops), 3) if ops else 0,
        "p99": percentile(ops, 99),
        "max": ops[-1] if ops else 0,
    }
    out = {
        "shots": shots_total,
        "mhz": args.mhz,
        "ok": not errors,
        "errors": errors,
        "phases": stats,
        "accelerator_ops_per_decode": ops_stats,
    }
    with open(args.out, "w") as f:
        json.dump(out, f, indent=1)
    for name, s in stats.items():
        print("%-34s n=%d p50=%d p99=%d max=%d cycles  (%d / %d / %d ns)" % (
            name, s["samples"], s["p50_cycles"], s["p99_cycles"], s["max_cycles"],
            s["p50_ns"], s["p99_ns"], s["max_ns"]))
    print("accelerator ops per decode: n=%d p50=%d mean=%.3f p99=%d max=%d"
          % (ops_stats["samples"], ops_stats["p50"], ops_stats["mean"], ops_stats["p99"], ops_stats["max"]))
    print("shots=%d" % shots_total)
    for e in errors:
        print("ERROR " + e)
    if errors:
        sys.exit(1)
    print("PASS byte-exact in every batch, probe read back in every batch")


if __name__ == "__main__":
    main()
