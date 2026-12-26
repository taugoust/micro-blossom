#!/usr/bin/env python3
"""Parse the access probe of an on-core bench run (the PROBE lines of oncore-run.tcl, service.c oncore_probe_run).

  oncore_probe.py PROBE.log OUT.json [--mhz 737]

One block per attribute variant. Per case, the probe gives the PMU cycles of its repetitions (8 repetitions of
32 iterations); per access cost = (fastest repetition per iteration - the empty loop's fastest per iteration)
/ accesses per iteration, and the same from the mean. The run fails if a variant's status is not 0 (2: the
version read at the window failed), its state is not done, or SCTLR after the run differs from SCTLR before.
"""

import argparse
import json
import re
import sys

CASES = [
    ("empty loop (baseline)", 0),
    ("LDR 0x000", 1),
    ("LDR 0x008", 1),
    ("LDRD 0x000", 1),
    ("LDRD 0x008", 1),
    ("STRH 0 0x018", 1),
    ("STR 0 0x018", 1),
    ("LDR 0x000 + LDR 0x008", 2),
    ("LDRD 0x000 + LDRD 0x008", 2),
    ("STR + STR 0x018", 2),
    ("STR 0x018, LDR 0x000", 2),
    ("LDR 0x000, STR 0x018", 2),
    ("STR 0x018, DSB", 1),
    ("STR 0x018, DSB, LDR 0x000", 2),
    ("4 x STR 0x018", 4),
    ("4 x LDR 0x000", 4),
]
VARIANTS = {
    0: "default map (MPU off)",
    1: "Strongly-ordered (MPU region 11)",
    2: "Shareable Device (MPU region 11)",
    3: "Normal non-cacheable (MPU region 11)",
}
HEADER_WORDS = 8  # magic, status, variant, reps, per_rep, sctlr_before, sctlr_after, mpu_regions
CASE_WORDS = 4  # total, best, ops, reserved


def parse_probe_line(line):
    fields = dict(re.findall(r"(\w+)=([^\s]+)", line))
    words = [int(v) for v in fields["words"].split(",")] if fields.get("words") else []
    return fields, words


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("out")
    ap.add_argument("--mhz", type=float, default=737.0)
    args = ap.parse_args()

    with open(args.log) as f:
        lines = [line for line in f if line.startswith("PROBE ")]
    errors = []
    results = {}
    for line in lines:
        fields, words = parse_probe_line(line)
        variant = int(fields.get("variant", "-1"))
        label = "variant %d" % variant
        if len(words) != HEADER_WORDS + CASE_WORDS * len(CASES):
            errors.append("%s: %d words, expected %d" % (label, len(words), HEADER_WORDS + CASE_WORDS * len(CASES)))
            continue
        status = words[1]
        reps, per_rep = words[3], words[4]
        sctlr_before, sctlr_after, mpu_regions = words[5], words[6], words[7]
        if fields.get("state") != "2":
            errors.append("%s: state %s, not done" % (label, fields.get("state")))
        if status != 0:
            errors.append("%s: probe status %d (1 refused, 2 window version read failed)" % (label, status))
        if sctlr_before != sctlr_after:
            errors.append("%s: SCTLR after the run %#x differs from before %#x" % (label, sctlr_after, sctlr_before))
        cases = []
        for index, (name, ops) in enumerate(CASES):
            base = HEADER_WORDS + CASE_WORDS * index
            total, best, logged_ops = words[base], words[base + 1], words[base + 2]
            if logged_ops != ops:
                errors.append("%s: case %d logs %d accesses per iteration, expected %d" % (label, index, logged_ops, ops))
            cases.append({"name": name, "ops": ops, "total": total, "best": best,
                          "mean_per_iteration": total / float(reps * per_rep), "best_per_iteration": best / float(per_rep)})
        base_mean = cases[0]["mean_per_iteration"]
        base_best = cases[0]["best_per_iteration"]
        for case in cases:
            if case["ops"]:
                case["mean_per_access"] = (case["mean_per_iteration"] - base_mean) / case["ops"]
                case["best_per_access"] = (case["best_per_iteration"] - base_best) / case["ops"]
                case["best_per_access_ns"] = case["best_per_access"] * 1000.0 / args.mhz
            else:
                case["mean_per_access"] = None
                case["best_per_access"] = None
                case["best_per_access_ns"] = None
        results[str(variant)] = {
            "variant": VARIANTS.get(variant, "unknown"),
            "reps": reps,
            "per_rep": per_rep,
            "sctlr_before": sctlr_before,
            "sctlr_after": sctlr_after,
            "mpu_regions": mpu_regions,
            "status": status,
            "cases": cases,
        }

    out = {"mhz": args.mhz, "ok": not errors, "errors": errors, "variants": results}
    with open(args.out, "w") as f:
        json.dump(out, f, indent=1)
    for key in sorted(results, key=int):
        block = results[key]
        print("variant %s: %s  (status %d, SCTLR %#x, MPU regions %d)"
              % (key, block["variant"], block["status"], block["sctlr_before"], block["mpu_regions"]))
        print("  %-30s ops  cycles/iter(best)  cycles/access(best)  ns/access(best)" % "case")
        for case in block["cases"]:
            if case["ops"]:
                print("  %-30s %3d  %15.1f  %19.1f  %15.1f" % (
                    case["name"], case["ops"], case["best_per_iteration"], case["best_per_access"],
                    case["best_per_access_ns"]))
            else:
                print("  %-30s %3d  %15.1f" % (case["name"], case["ops"], case["best_per_iteration"]))
    for e in errors:
        print("ERROR " + e)
    if errors or not results:
        if not results:
            print("ERROR no PROBE lines in %s" % args.log)
        sys.exit(1)
    print("PASS probe: %d variants, SCTLR restored in each" % len(results))


if __name__ == "__main__":
    main()
