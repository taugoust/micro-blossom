#!/usr/bin/env python3
"""Parse an on-core bench run (one BATCH line per batch, from oncore-run.tcl).

  oncore_parse.py RUN.log MANIFEST.json OUT.json [--mhz 737]

Checks each batch: the firmware's own CRC check (mismatches), decode statuses, the probe word
(OCM write and read-back), the number of shots returned. Percentiles follow the A72 bench
(nearest rank over all decodes): p50, p99 and max per phase, in PMU cycles and at --mhz.

Headline (the A72-matching span, see README.md): solve + readout + prematch. The A72 times from the
first add_defect to the matching readout; the offloading prematch completion is inside that
decode on the A72 (micro-blossom 4a49fb0, decode.rs), so it is included here.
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

WORD_FIELDS = ["status", "operations", "crc_ok", "crc", "pre", "solve", "readout", "prematch",
               "materialize", "reset", "total"]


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
    expected_batches = {i: b for i, b in enumerate(manifest["batches"])}
    errors = []
    shots_total = 0
    mismatches_total = 0
    status_failures_total = 0
    probe_fail = 0
    rows = []
    seen = set()
    with open(args.log) as f:
        for line in f:
            if not line.startswith("BATCH "):
                continue
            index = int(line.split()[1])
            fields, words = parse_batch_line(line)
            seen.add(index)
            spec = expected_batches.get(index)
            if spec is None:
                errors.append("batch %d not in manifest" % index)
                continue
            shots = int(fields.get("shots", "0"))
            if shots != spec["shots"]:
                errors.append("batch %d returned %d shots, manifest %d" % (index, shots, spec["shots"]))
            if fields.get("state") != "2":
                errors.append("batch %d state %s" % (index, fields.get("state")))
            if int(fields.get("probe", "-1")) != int(fields.get("probe_back", "-2")):
                probe_fail += 1
            mismatches = int(fields.get("mismatches", "-1"))
            status_failures = int(fields.get("status_failures", "-1"))
            mismatches_total += max(mismatches, 0)
            status_failures_total += max(status_failures, 0)
            shots_total += shots
            if len(words) != shots * len(WORD_FIELDS):
                errors.append("batch %d has %d words, expected %d" % (index, len(words), shots * len(WORD_FIELDS)))
                continue
            for k in range(shots):
                rec = dict(zip(WORD_FIELDS, words[k * len(WORD_FIELDS):(k + 1) * len(WORD_FIELDS)]))
                rec["batch"] = index
                rec["shot"] = spec["first_shot"] + k
                rows.append(rec)

    missing = sorted(set(expected_batches) - seen)
    if missing:
        errors.append("batches not in the log: %s" % missing)
    if probe_fail:
        errors.append("probe word differs in %d batches (OCM write/read-back)" % probe_fail)
    if mismatches_total:
        errors.append("%d shots differ from the expected correction CRC" % mismatches_total)
    if status_failures_total:
        errors.append("%d shots returned a non-OK decode status" % status_failures_total)
    if shots_total != manifest["total_shots"]:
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
    out = {
        "shots": shots_total,
        "mhz": args.mhz,
        "mismatches": mismatches_total,
        "status_failures": status_failures_total,
        "probe_failures": probe_fail,
        "errors": errors,
        "phases": stats,
    }
    with open(args.out, "w") as f:
        json.dump(out, f, indent=1)
    for name, s in stats.items():
        print("%-34s n=%d p50=%d p99=%d max=%d cycles  (%d / %d / %d ns)" % (
            name, s["samples"], s["p50_cycles"], s["p99_cycles"], s["max_cycles"],
            s["p50_ns"], s["p99_ns"], s["max_ns"]))
    print("shots=%d mismatches=%d status_failures=%d" % (shots_total, mismatches_total, status_failures_total))
    if errors:
        for e in errors:
            print("ERROR " + e)
        sys.exit(1)
    print("PASS byte-exact in every batch")


if __name__ == "__main__":
    main()
