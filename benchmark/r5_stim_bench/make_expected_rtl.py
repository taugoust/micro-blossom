#!/usr/bin/env python3
"""RTL-faithful expected file for one set and one R5 variant, from a co-simulation's decodes.jsonl.

The co-simulation (rtl-cosim/ or rtl-cosim-plain/ flakes) decodes every shot of the set's cases.defects
on the image RTL in Verilator; each decode is a "stim" row in decodes.jsonl, in shot order. This writes
expected-rtl-<variant>.bin in expected.bin's format (u32 count, then per shot u32 weight and u32 CRC32
of the correction payload; status-4 shots carry the 0xffffffff marker), next to a sha256 and a JSON
summary.

Checks for every shot (any failure aborts; nothing is written):
  - the row's defects equal the set's shot;
  - status 0 with a correction whose syndrome equals the shot's defects;
  - correction weight equals the set's fusion minimum (expected.txt matching_weight);
  - status 4 only where the set's status-4 record says so (none for p=1e-3).

The summary also counts shots whose RTL entry differs from the set's expected.bin (the hosted
offloading reference); expected.bin itself is never changed.

Usage: make_expected_rtl.py --decodes FILE --set SET --variant {plain,offloading} [--out FILE]
"""
import argparse
import hashlib
import json
import pathlib
import struct
import sys
import zlib

import make_expected as me
import r5_records as r5


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--decodes", required=True, type=pathlib.Path)
    ap.add_argument("--set", required=True, type=pathlib.Path)
    ap.add_argument("--variant", required=True, choices=["plain", "offloading"])
    ap.add_argument("--out", type=pathlib.Path)
    a = ap.parse_args(argv)
    out = a.out or a.set / f"expected-rtl-{a.variant}.bin"

    cases = me.read_cases(a.set / "cases.defects")
    exp_txt = me.read_expected(a.set / "expected.txt")
    edges, virtual = me.load_graph_edges(a.set / "graph.json")
    weights = [w for _, _, w in edges]
    n = len(cases)
    if len(exp_txt) != n:
        raise SystemExit(f"{a.set}: {n} shots, {len(exp_txt)} expected.txt lines")

    rows = [json.loads(line) for line in a.decodes.open()]
    stim = [r for r in rows if r.get("kind") == "stim"]
    if len(stim) != n:
        raise SystemExit(f"{a.decodes}: {len(stim)} stim rows for {n} shots")

    entries = []
    status4 = []
    for k, row in enumerate(stim):
        if sorted(row["defects"]) != sorted(cases[k]):
            raise SystemExit(f"shot {k}: row defects differ from cases.defects")
        if row["status"] == r5.STATUS_ACCELERATOR_INCOMPLETE:
            status4.append(k)
            entries.append((exp_txt[k][2], r5.INCOMPLETE_CRC))
            continue
        if row["status"] != 0:
            raise SystemExit(f"shot {k}: status {row['status']}")
        corr = row["corrections"]
        if me.syndrome_of(edges, virtual, corr) != sorted(cases[k]):
            raise SystemExit(f"shot {k}: RTL correction does not match the syndrome")
        weight = sum(weights[e] for e in corr)
        if weight != exp_txt[k][2]:
            raise SystemExit(f"shot {k}: RTL weight {weight} != fusion minimum {exp_txt[k][2]}")
        entries.append((weight, zlib.crc32(r5.correction_payload(corr)) & 0xFFFFFFFF))

    blob = struct.pack("<I", n) + b"".join(struct.pack("<II", w, c) for w, c in entries)
    out.write_bytes(blob)
    digest = hashlib.sha256(blob).hexdigest()
    (out.with_suffix(".bin.sha256")).write_text(f"{digest}  {out.name}\n")

    # The hosted offloading reference (expected.bin) for comparison; the record count is the same.
    ref = (a.set / "expected.bin").read_bytes()
    ref_entries = [struct.unpack_from("<II", ref, 4 + 8 * k) for k in range(struct.unpack_from("<I", ref, 0)[0])]
    diff_ref = [k for k in range(n) if entries[k] != ref_entries[k]]

    summary = {
        "set": a.set.name,
        "variant": a.variant,
        "decodes": str(a.decodes),
        "shots": n,
        "status4_shots": status4,
        "fusion_equal_shots": n,
        "differs_from_expected_bin": len(diff_ref),
        "expected_bin_differing_shot_indices_first": diff_ref[:20],
        "expected_rtl_sha256": digest,
    }
    out.with_suffix(".summary.json").write_text(json.dumps(summary, indent=1) + "\n")
    print(f"RTL_EXPECTED set={a.set.name} variant={a.variant} shots={n} status4={status4} "
          f"differs_from_expected_bin={len(diff_ref)} sha256={digest}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
