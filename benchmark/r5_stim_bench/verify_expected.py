#!/usr/bin/env python3
"""Independent check of a set's expected.bin: every shot, rerun on the R5 service model.

Reads the set's shots.bin by its own layout (not cases.defects), builds each request, runs the
hosted R5 model (bin/hosted-d9) over all shots in parallel shards, and compares every shot with
expected.bin and expected.txt:

  record layout, per shot k (byte offsets, little-endian):
    expected.bin:  u32 shot count at 0; shot k at 4 + 8k: u32 weight, then u32 CRC32 at 4 + 8k + 4
    shots.bin:     u32 shot count at 0; shot k: u16 n, n x u16 vertices, padded to a multiple of 4 B
    expected.txt:  line k (index=k), matching_weight field

A shot whose model response is status 4 must have the marker CRC 0xffffffff in expected.bin.
Any other mismatch is reported with the shot index. Writes verify.txt into the set directory.

Usage: verify_expected.py --set SET --hosted BIN --work WORK [--jobs 8]
"""
import argparse
import collections
import concurrent.futures
import json
import pathlib
import struct
import sys
import zlib

import make_expected as me
import r5_records as r5


def read_shots_bin(path):
    raw = pathlib.Path(path).read_bytes()
    count = struct.unpack_from("<I", raw, 0)[0]
    pos, shots = 4, []
    for _ in range(count):
        n = struct.unpack_from("<H", raw, pos)[0]
        shots.append(list(struct.unpack_from(f"<{n}H", raw, pos + 2)) if n else [])
        pos += (2 + 2 * n + 3) // 4 * 4
    if pos != len(raw):
        raise SystemExit(f"{path}: {len(raw) - pos} trailing bytes")
    return shots


def read_expected_bin(path):
    raw = pathlib.Path(path).read_bytes()
    count = struct.unpack_from("<I", raw, 0)[0]
    if len(raw) != 4 + 8 * count:
        raise SystemExit(f"{path}: size {len(raw)} is not 4 + 8 x {count}")
    return [struct.unpack_from("<II", raw, 4 + 8 * k) for k in range(count)]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--set", required=True, type=pathlib.Path)
    ap.add_argument("--hosted", required=True)
    ap.add_argument("--work", required=True, type=pathlib.Path)
    ap.add_argument("--jobs", type=int, default=8)
    a = ap.parse_args(argv)
    a.work.mkdir(parents=True, exist_ok=True)

    shots = read_shots_bin(a.set / "shots.bin")
    cases = me.read_cases(a.set / "cases.defects")
    if shots != cases:
        raise SystemExit("shots.bin and cases.defects differ")
    exp_bin = read_expected_bin(a.set / "expected.bin")
    exp_txt = me.read_expected(a.set / "expected.txt")
    edges, virtual = me.load_graph_edges(a.set / "graph.json")
    weights = [w for _, _, w in edges]
    n = len(shots)
    if len(exp_bin) != n or len(exp_txt) != n:
        raise SystemExit("shot counts differ between shots.bin, expected.bin and expected.txt")

    jobs = max(1, min(a.jobs, n))
    bounds = [round(i * n / jobs) for i in range(jobs + 1)]
    paths = []
    for s in range(jobs):
        path = a.work / f"verify-requests-{s:02d}.txt"
        with open(path, "w") as f:
            for k in range(bounds[s], bounds[s + 1]):
                f.write(f"v{k:06d} {r5.build_request(shots[k]).hex()}\n")
        paths.append(path)

    responses = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        def run(path):
            local = {}
            me.run_hosted(a.hosted, path, lambda cid, resp: local.__setitem__(int(cid[1:]), resp))
            return local
        for fut in [pool.submit(run, p) for p in paths]:
            responses.update(fut.result())
    if len(responses) != n:
        raise SystemExit(f"the model answered {len(responses)} of {n} shots")

    mismatches = []
    status_counts = collections.Counter()
    status4 = []
    for k in range(n):
        rec = r5.parse_response(responses[k])
        status_counts[rec["status"]] += 1
        weight_ref = exp_txt[k][2]
        if rec["status"] == r5.STATUS_ACCELERATOR_INCOMPLETE:
            status4.append(k)
            want = (weight_ref, r5.INCOMPLETE_CRC)
            if exp_bin[k] != want:
                mismatches.append((k, "status 4 entry", exp_bin[k], want))
            continue
        if rec["status"] != 0:
            mismatches.append((k, f"status {rec['status']}", None, None))
            continue
        weight = sum(weights[e] for e in rec["edges"])
        crc = zlib.crc32(r5.correction_payload(rec["edges"])) & 0xFFFFFFFF
        if weight != weight_ref:
            mismatches.append((k, "weight vs expected.txt", weight, weight_ref))
            continue
        if me.syndrome_of(edges, virtual, rec["edges"]) != sorted(shots[k]):
            mismatches.append((k, "syndrome", None, None))
            continue
        if exp_bin[k] != (weight, crc):
            mismatches.append((k, "expected.bin entry", exp_bin[k], (weight, crc)))

    report = {
        "set": str(a.set),
        "shots": n,
        "checked_against_model": n,
        "status_counts": {str(s): c for s, c in sorted(status_counts.items())},
        "status4_shots": status4,
        "mismatches": len(mismatches),
        "expected_bin_sha256": __import__("hashlib").sha256((a.set / "expected.bin").read_bytes()).hexdigest(),
    }
    (a.set / "verify.json").write_text(json.dumps(report, indent=1) + "\n")
    for k, why, got, want in mismatches[:20]:
        print(f"VERIFY_MISMATCH shot={k} {why} got={got} want={want}")
    print(f"VERIFY set={a.set} shots={n} status_counts={dict(status_counts)} status4={status4} "
          f"mismatches={len(mismatches)}")
    return 0 if not mismatches else 1


if __name__ == "__main__":
    sys.exit(main())
