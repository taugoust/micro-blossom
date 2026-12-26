#!/usr/bin/env python3
"""Parse an on-core bench run (one BATCH line per batch, from oncore-run.tcl).

  oncore_parse.py RUN.log MANIFEST.json OUT.json [--mhz 737]

Per batch the run fails unless: the batch is in the manifest with the right shot count; its state is done (2);
its OCM probe read back (write check); the result words are complete; and the firmware's mismatch and
status counters equal the expected-status shots of the manifest (expected_failures), with first_bad the first
of them. An expected-status shot (an accelerator status that the expected table records, e.g. status 4) is
counted, not a mismatch. Any other mismatch or status fails its batch, which is named.

Empty shots (no defects; ops == 0): the decoder returns before its first stamp, so the firmware's `pre` word
is not a measurement (it is the stamp value minus the call start, which wraps). The parser sets `pre` to 0 for
ops == 0 shots and checks the empty count against the manifest. The firmware is not changed.

Groups: all decoded shots, non-empty shots only, and the empty fraction. Timing statistics exclude the
expected-status shots (counted in expected_status). Percentiles are nearest rank (as the A72 bench).
Phase names: pre, solve, readout, prematch, materialize, reset, total; headline_solve_readout_prematch is the
A72-matching span (README section 1). Accelerator ops per decode: 64-bit window operations (p50, mean, p99, max).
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
NO_BAD = 0xFFFFFFFF


def percentile(sorted_values, percent):
    if not sorted_values:
        return 0
    rank = max(1, math.ceil(percent * len(sorted_values) / 100))
    return sorted_values[rank - 1]


def parse_batch_line(line):
    fields = dict(re.findall(r"(\w+)=([^\s]+)", line))
    words = [int(v) for v in fields["words"].split(",")] if fields.get("words") else []
    return fields, words


def stats_of(rows, mhz):
    out = {}
    for name, parts in PHASES:
        values = sorted(sum(r[p] for p in parts) for r in rows)
        out[name] = {
            "p50_cycles": percentile(values, 50),
            "p99_cycles": percentile(values, 99),
            "max_cycles": values[-1] if values else 0,
            "p50_ns": round(percentile(values, 50) * 1000.0 / mhz),
            "p99_ns": round(percentile(values, 99) * 1000.0 / mhz),
            "max_ns": round((values[-1] if values else 0) * 1000.0 / mhz),
            "samples": len(values),
        }
    ops = sorted(r["ops"] for r in rows)
    out["accelerator_ops_per_decode"] = {
        "samples": len(ops),
        "p50": percentile(ops, 50),
        "mean": round(sum(ops) / len(ops), 3) if ops else 0,
        "p99": percentile(ops, 99),
        "max": ops[-1] if ops else 0,
    }
    return out


def new_acc():
    return {"rows": [], "expected_status": 0, "expected_status_list": [], "empty": 0, "shots": 0}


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
    accs = {}           # lever -> accumulator (decoded shots with timing, expected-status shots counted apart)
    seen = set()        # (batch, lever)
    with open(args.log) as f:
        lines = [line for line in f if line.startswith("BATCH ")]
    for line in lines:
        index = int(line.split()[1])
        fields, words = parse_batch_line(line)
        # A line carries batch=<manifest index> and lever=<lever> (the interleaved lever runs); a line without
        # them is batch <index> of lever 0.
        batch = int(fields.get("batch", index))
        lever = int(fields.get("lever", 0))
        spec = specs.get(batch)
        if spec is None:
            errors.append("batch %d is not in the manifest" % batch)
            continue
        seen.add((batch, lever))
        acc = accs.setdefault(lever, new_acc())
        label = "batch %d lever %d" % (batch, lever)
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
        exp_local = spec.get("expected_failures", [])
        mismatches = int(fields.get("mismatches", "-1"))
        status_failures = int(fields.get("status_failures", "-1"))
        first_bad = int(fields.get("first_bad", str(NO_BAD)))
        if mismatches != len(exp_local) or status_failures != len(exp_local):
            problems.append("%d mismatches and %d status failures, expected status shots %d"
                            % (mismatches, status_failures, len(exp_local)))
        elif exp_local and first_bad != exp_local[0]:
            problems.append("first bad shot %d, expected status shot %d" % (first_bad, exp_local[0]))
        elif not exp_local and first_bad != NO_BAD:
            problems.append("first bad shot %d with no expected status" % first_bad)
        if len(words) != shots * len(WORD_FIELDS):
            problems.append("%d result words, expected %d" % (len(words), shots * len(WORD_FIELDS)))
        if problems:
            errors.append("%s: %s" % (label, "; ".join(problems)))
            continue
        acc["shots"] += shots
        exp_set = set(exp_local)
        for k in range(shots):
            rec = dict(zip(WORD_FIELDS, words[k * len(WORD_FIELDS):(k + 1) * len(WORD_FIELDS)]))
            if k in exp_set:
                acc["expected_status"] += 1
                acc["expected_status_list"].append(spec["first_shot"] + k)
                continue
            if rec["ops"] == 0:
                rec["pre"] = 0  # empty shot: no stamp was taken (see the module docstring)
                acc["empty"] += 1
            rec["batch"] = batch
            rec["lever"] = lever
            rec["shot"] = spec["first_shot"] + k
            acc["rows"].append(rec)

    levers = sorted(accs) if accs else [0]
    for lever in levers:
        missing = sorted(b for b in specs if (b, lever) not in seen)
        if missing:
            errors.append("lever %d: batches not in the log: %s" % (lever, missing))
        acc = accs.get(lever, new_acc())
        expected_empty = manifest.get("empty_shots")
        if not missing and expected_empty is not None and expected_empty != acc["empty"]:
            errors.append("lever %d: empty shots %d, manifest %d" % (lever, acc["empty"], expected_empty))
        if not missing and acc["shots"] != manifest["total_shots"]:
            errors.append("lever %d: decoded %d shots of %d" % (lever, acc["shots"], manifest["total_shots"]))

    by_lever = {}
    for lever in levers:
        acc = accs.get(lever, new_acc())
        rows_all = acc["rows"]
        nonempty = [r for r in rows_all if r["ops"] != 0]
        n_all = len(rows_all)
        n_empty = sum(1 for r in rows_all if r["ops"] == 0)
        by_lever[str(lever)] = {
            "shots_decoded": acc["shots"],
            "expected_status_shots": acc["expected_status"],
            "expected_status_list": acc["expected_status_list"],
            "columns": {
                "all": {"shots": n_all, **stats_of(rows_all, args.mhz)},
                "nonempty": {"shots": len(nonempty), **stats_of(nonempty, args.mhz)},
            },
            "empty": {"shots": n_empty, "fraction": round(n_empty / n_all, 6) if n_all else 0},
        }
    first = by_lever[str(levers[0])]
    out = {
        "mhz": args.mhz,
        "ok": not errors,
        "errors": errors,
        "shots_total": manifest["total_shots"],
        "levers": levers,
        "shots_decoded": first["shots_decoded"],
        "expected_status_shots": first["expected_status_shots"],
        "expected_status_list": first["expected_status_list"],
        "columns": first["columns"],
        "empty": first["empty"],
        "by_lever": by_lever,
    }
    with open(args.out, "w") as f:
        json.dump(out, f, indent=1)
    lines_out = []
    for lever in levers:
        bl = by_lever[str(lever)]
        lines_out.append("lever %d: shots total=%d decoded=%d expected_status=%d empty=%d (fraction %.4f)"
                         % (lever, manifest["total_shots"], bl["shots_decoded"], bl["expected_status_shots"],
                            bl["empty"]["shots"], bl["empty"]["fraction"]))
        for group in ("all", "nonempty"):
            g = bl["columns"][group]
            d = g["headline_solve_readout_prematch"]
            lines_out.append("  [%s] n=%d decode span p50=%d p99=%d max=%d cycles (%d / %d / %d ns)"
                             % (group, g["shots"], d["p50_cycles"], d["p99_cycles"], d["max_cycles"],
                                d["p50_ns"], d["p99_ns"], d["max_ns"]))
            for name, _ in PHASES[:7]:
                s = g[name]
                lines_out.append("      %-12s p50=%d p99=%d max=%d cycles" % (name, s["p50_cycles"], s["p99_cycles"],
                                                                          s["max_cycles"]))
            o = g["accelerator_ops_per_decode"]
            lines_out.append("      accelerator ops per decode: p50=%d mean=%.3f p99=%d max=%d"
                             % (o["p50"], o["mean"], o["p99"], o["max"]))
    for line in lines_out:
        print(line)
    for e in errors:
        print("ERROR " + e)
    if errors:
        sys.exit(1)
    print("PASS byte-exact in every batch and lever (expected-status shots counted), probe read back in every batch")


if __name__ == "__main__":
    main()
