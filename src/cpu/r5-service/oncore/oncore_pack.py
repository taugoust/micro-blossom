#!/usr/bin/env python3
"""On-core bench: shot sets, expected outputs, batch files.

Default set format (shared with the Stim set generator):
  shots.bin      u32 count; per shot: u16 n, n x u16 defect vertex (little-endian), padded to 4 bytes.
  expected-<v>.bin  u32 count; per shot u32 CRC32 (IEEE, zlib) over the correction as bytes:
                 u16 correction count, then the correction edges as u16 (little-endian).
                 A shot whose decode status is not OK has no correction: its CRC is that of an empty
                 correction (what the firmware computes after a failed decode), and it is listed in
                 failures-<v>.json with its status. The bench counts those shots as expected statuses.
  failures-<v>.json  {"variant": v, "failures": [{"shot": i, "status": s}, ...]}

Batch file (loaded at the OCM bench base with xsdb dow -data):
  u32 count; shot records; u32 count; u32 CRC32 per shot.
  The manifest gives shot_bytes and expected_offset, and per batch: expected_failures (local shot indices
  with an expected status), expected_statuses, and empty_shots (shots with no defects).

Commands:
  golden   --golden G.json [--repeat K] --out DIR      a set from a golden JSON (cases with defects, edges).
  model    --set DIR --model M.bin --variant V [--worker-expected E.bin] --out DIR
           the expected file of variant V from the hosted model's output (oncore_model.c), with a
           cross-check against another expected table (the Stim worker's, which uses another CRC convention).
  batches  --set DIR --variant V [--max-shots 1024] [--max-bytes 98304] --out DIR
  smoke    --set DIR --variant V [--shots 6] --out DIR        the first N shots as one batch (the smoke gate).
  tcllist  --manifest M --dir D                               the xsdb batch list for oncore-run.tcl.in.
  crc      --golden G.json                                    the per-case CRC32 values.
"""

import argparse
import json
import os
import struct
import sys
import zlib

BATCH_SHOTS_MAX = 1024
BATCH_BYTES_MAX = 98304  # the bench shot buffer (oncore_shots) in the firmware
NO_BAD_SHOT = 0xFFFFFFFF


def correction_bytes(edges):
    return struct.pack("<H", len(edges)) + struct.pack("<%dH" % len(edges), *edges)


def correction_crc(edges):
    return zlib.crc32(correction_bytes(edges)) & 0xFFFFFFFF


def record_bytes(defects):
    raw = 2 + 2 * len(defects)
    return raw + ((-raw) % 4)


def encode_record(defects):
    body = struct.pack("<H", len(defects)) + struct.pack("<%dH" % len(defects), *defects)
    return body + b"\0" * ((-len(body)) % 4)


def write_set(out_dir, shots, edges_list):
    os.makedirs(out_dir, exist_ok=True)
    records = b"".join(encode_record(d) for d in shots)
    with open(os.path.join(out_dir, "shots.bin"), "wb") as f:
        f.write(struct.pack("<I", len(shots)) + records)
    expected = struct.pack("<I", len(shots)) + b"".join(
        struct.pack("<I", correction_crc(e)) for e in edges_list)
    with open(os.path.join(out_dir, "expected-golden.bin"), "wb") as f:
        f.write(expected)
    return len(shots), len(records)


def cmd_golden(args):
    with open(args.golden) as f:
        golden = json.load(f)
    shots, edges = [], []
    for _ in range(args.repeat):
        for case in golden["cases"]:
            if not isinstance(case.get("edges"), list):
                sys.exit("golden case %s has no edges list" % case.get("id"))
            shots.append([int(v) for v in case["defects"]])
            edges.append([int(v) for v in case["edges"]])
    count, nbytes = write_set(args.out, shots, edges)
    print("SET shots=%d record_bytes=%d out=%s" % (count, nbytes, args.out))


def read_set(set_dir, variant=None):
    """Returns (shots.bin bytes, [(offset, defects)], [crc per shot], [(shot, status)] failures)."""
    with open(os.path.join(set_dir, "shots.bin"), "rb") as f:
        data = f.read()
    name = "expected-%s.bin" % variant if variant else "expected.bin"
    with open(os.path.join(set_dir, name), "rb") as f:
        expected = f.read()
    count = struct.unpack_from("<I", data, 0)[0]
    records = []
    offset = 4
    for _ in range(count):
        n = struct.unpack_from("<H", data, offset)[0]
        defects = list(struct.unpack_from("<%dH" % n, data, offset + 2))
        records.append((offset, defects))
        offset += (2 + 2 * n + 3) & ~3
    if offset != len(data):
        sys.exit("shots.bin: %d trailing bytes" % (len(data) - offset))
    if struct.unpack_from("<I", expected, 0)[0] != count:
        sys.exit("%s count differs from shots.bin" % name)
    crcs = list(struct.unpack_from("<%dI" % count, expected, 4))
    failures = []
    if variant:
        fpath = os.path.join(set_dir, "failures-%s.json" % variant)
        if os.path.exists(fpath):
            with open(fpath) as f:
                failures = [(int(x["shot"]), int(x["status"])) for x in json.load(f)["failures"]]
    return data, records, crcs, failures


def failure_map(failures):
    return {shot: status for shot, status in failures}


def batch_extras(first, count, records, fmap):
    """Per batch: expected failures (local indices), statuses, empty shots."""
    local = []
    statuses = []
    empty = 0
    for k in range(count):
        shot = first + k
        if not records[shot][1]:
            empty += 1
        if shot in fmap:
            local.append(k)
            statuses.append(fmap[shot])
    return local, statuses, empty


def cmd_batches(args):
    data, records, crcs, failures = read_set(args.set, args.variant)
    fmap = failure_map(failures)
    os.makedirs(args.out, exist_ok=True)
    manifest = []
    start = 0
    while start < len(records):
        shots = 0
        used = 0
        while start + shots < len(records) and shots < args.max_shots:
            size = record_bytes(records[start + shots][1])
            # header + records + expected count + expected CRCs must fit the batch buffer
            if 4 + used + size + 4 + 4 * (shots + 1) > args.max_bytes:
                break
            used += size
            shots += 1
        if shots == 0:
            sys.exit("shot %d does not fit a batch of %d bytes" % (start, args.max_bytes))
        first = records[start][0]
        last = records[start + shots - 1]
        last_end = last[0] + record_bytes(last[1])
        body = data[first:last_end]
        batch = struct.pack("<I", shots) + body + struct.pack("<I", shots) + b"".join(
            struct.pack("<I", crcs[start + k]) for k in range(shots))
        name = "batch-%04d.bin" % len(manifest)
        with open(os.path.join(args.out, name), "wb") as f:
            f.write(batch)
        local, statuses, empty = batch_extras(start, shots, records, fmap)
        manifest.append({
            "file": name,
            "first_shot": start,
            "shots": shots,
            "shot_bytes": used,
            "expected_offset": 4 + used,
            "bytes": len(batch),
            "expected_failures": local,
            "expected_statuses": statuses,
            "empty_shots": empty,
        })
        start += shots
    with open(os.path.join(args.out, "manifest.json"), "w") as f:
        json.dump({"variant": args.variant, "batches": manifest, "total_shots": len(records),
                   "expected_failure_shots": len(failures), "empty_shots": sum(b["empty_shots"] for b in manifest)},
                  f, indent=1)
    print("BATCHES variant=%s count=%d shots=%d expected_status=%d out=%s"
          % (args.variant, len(manifest), len(records), len(failures), args.out))


def cmd_smoke(args):
    """A smoke batch: the first N shots of the set as one batch file and its manifest. It gates the timed
    batches: its probe, CRCs and bound state are checked before any timing is read."""
    data, records, crcs, failures = read_set(args.set, args.variant)
    fmap = failure_map(failures)
    shots = min(args.shots, len(records))
    if shots == 0:
        sys.exit("smoke: the set is empty")
    os.makedirs(args.out, exist_ok=True)
    used = sum(record_bytes(records[k][1]) for k in range(shots))
    body = data[4:4 + used]
    batch = struct.pack("<I", shots) + body + struct.pack("<I", shots) + b"".join(
        struct.pack("<I", crcs[k]) for k in range(shots))
    name = "batch-0000.bin"
    with open(os.path.join(args.out, name), "wb") as f:
        f.write(batch)
    local, statuses, empty = batch_extras(0, shots, records, fmap)
    manifest = {"variant": args.variant,
                "batches": [{"file": name, "first_shot": 0, "shots": shots, "shot_bytes": used,
                             "expected_offset": 4 + used, "bytes": len(batch),
                             "expected_failures": local, "expected_statuses": statuses,
                             "empty_shots": empty}],
                "total_shots": shots, "expected_failure_shots": len(local), "empty_shots": empty}
    with open(os.path.join(args.out, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=1)
    print("SMOKE shots=%d expected_status=%d out=%s" % (shots, len(local), args.out))


def read_model(path):
    """oncore_model.c output: per shot u16 status, u16 count, count x u16 edges."""
    with open(path, "rb") as f:
        d = f.read()
    out = []
    off = 0
    while off < len(d):
        status, count = struct.unpack_from("<HH", d, off)
        off += 4
        edges = list(struct.unpack_from("<%dH" % count, d, off)) if count else []
        off += 2 * count
        out.append((status, edges))
    if off != len(d):
        sys.exit("%s: trailing bytes" % path)
    return out


def cmd_model(args):
    with open(os.path.join(args.set, "shots.bin"), "rb") as f:
        shots_count = struct.unpack_from("<I", f.read(4), 0)[0]
    model = read_model(args.model)
    if len(model) != shots_count:
        sys.exit("model output has %d shots, set has %d" % (len(model), shots_count))
    os.makedirs(args.out, exist_ok=True)
    crcs = []
    failures = []
    for i, (status, edges) in enumerate(model):
        if status != 0:
            failures.append({"shot": i, "status": status})
            edges = []  # the firmware's output after a failed decode: no correction
        crcs.append(correction_crc(edges))
    with open(os.path.join(args.out, "expected-%s.bin" % args.variant), "wb") as f:
        f.write(struct.pack("<I", shots_count) + b"".join(struct.pack("<I", c) for c in crcs))
    with open(os.path.join(args.out, "failures-%s.json" % args.variant), "w") as f:
        json.dump({"variant": args.variant, "failures": failures}, f, indent=1)
    report = {"variant": args.variant, "shots": shots_count, "expected_status_shots": failures,
              "status_histogram": {}}
    for s in model:
        report["status_histogram"][str(s[0])] = report["status_histogram"].get(str(s[0]), 0) + 1
    if args.worker_expected:
        # The Stim worker's expected.bin: u32 count, then 8-byte records per shot: u32 correction weight
        # (fusion-blossom minimum), u32 CRC32 of the payload (u16 count, edges), 0xffffffff for status 4.
        # Read as records (not as a flat u32 array).
        with open(args.worker_expected, "rb") as f:
            wd = f.read()
        if struct.unpack_from("<I", wd, 0)[0] != shots_count or len(wd) != 4 + 8 * shots_count:
            sys.exit("worker expected.bin: not %d records of 8 bytes" % shots_count)
        weight = [struct.unpack_from("<II", wd, 4 + 8 * k)[0] for k in range(shots_count)]
        wcrc = [struct.unpack_from("<II", wd, 4 + 8 * k)[1] for k in range(shots_count)]
        graph_path = os.path.join(args.set, "graph.json")
        edge_weight = None
        if os.path.exists(graph_path):
            with open(graph_path) as f:
                edge_weight = [e["w"] for e in json.load(f)["weighted_edges"]]
        equal = 0
        marker = []
        differ = []
        weight_differ = []
        for i, (status, edges) in enumerate(model):
            if wcrc[i] == 0xFFFFFFFF:
                marker.append(i)
                if status == 0:
                    differ.append(i)
                continue
            if status != 0:
                differ.append(i)
                continue
            if crcs[i] == wcrc[i]:
                equal += 1
            else:
                differ.append(i)
            if edge_weight is not None and sum(edge_weight[x] for x in edges) != weight[i]:
                weight_differ.append(i)
        report["worker_crosscheck"] = {
            "layout": "records: u32 weight, u32 CRC32 (count-prefixed payload), marker 0xffffffff for status 4",
            "crc_equal": equal,
            "marker_shots": marker,
            "status_shots_of_model": [i for i, (s0, _) in enumerate(model) if s0 != 0],
            "differing_shots": len(differ),
            "first_differing_shots": differ[:20],
            "model_weight_differs_from_worker_weight": len(weight_differ),
            "first_weight_differences": weight_differ[:20],
        }
    with open(os.path.join(args.out, "crosscheck-%s.json" % args.variant), "w") as f:
        json.dump(report, f, indent=1)
    print("MODEL variant=%s shots=%d expected_status=%d out=%s" % (args.variant, shots_count, len(failures), args.out))


def cmd_tcllist(args):
    """The xsdb batch list: one {file shots shot_bytes expected_offset batch} item per batch (batch: manifest index)."""
    with open(args.manifest) as f:
        manifest = json.load(f)
    items = []
    for index, b in enumerate(manifest["batches"]):
        items.append("{%s %d %d %d %d}" % (os.path.join(args.dir, b["file"]), b["shots"], b["shot_bytes"],
                                           b["expected_offset"], index))
    print(" ".join(items))


def cmd_crc(args):
    with open(args.golden) as f:
        golden = json.load(f)
    for case in golden["cases"]:
        print("%s crc32=%08x edges=%s" % (case["id"], correction_crc(case["edges"]), case["edges"]))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    g = sub.add_parser("golden")
    g.add_argument("--golden", required=True)
    g.add_argument("--repeat", type=int, default=1)
    g.add_argument("--out", required=True)
    g.set_defaults(func=cmd_golden)
    m = sub.add_parser("model")
    m.add_argument("--set", required=True)
    m.add_argument("--model", required=True)
    m.add_argument("--variant", required=True)
    m.add_argument("--worker-expected")
    m.add_argument("--out", required=True)
    m.set_defaults(func=cmd_model)
    b = sub.add_parser("batches")
    b.add_argument("--set", required=True)
    b.add_argument("--variant", required=True)
    b.add_argument("--max-shots", type=int, default=BATCH_SHOTS_MAX)
    b.add_argument("--max-bytes", type=int, default=BATCH_BYTES_MAX)
    b.add_argument("--out", required=True)
    b.set_defaults(func=cmd_batches)
    sm = sub.add_parser("smoke")
    sm.add_argument("--set", required=True)
    sm.add_argument("--variant", required=True)
    sm.add_argument("--shots", type=int, default=6)
    sm.add_argument("--out", required=True)
    sm.set_defaults(func=cmd_smoke)
    tl = sub.add_parser("tcllist")
    tl.add_argument("--manifest", required=True)
    tl.add_argument("--dir", required=True)
    tl.set_defaults(func=cmd_tcllist)
    c = sub.add_parser("crc")
    c.add_argument("--golden", required=True)
    c.set_defaults(func=cmd_crc)
    args = parser.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
