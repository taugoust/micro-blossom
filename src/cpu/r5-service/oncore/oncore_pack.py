#!/usr/bin/env python3
"""On-core decode bench: shot sets and batch files.

Set format (default, shared with the Stim set generator):
  shots.bin     u32 count; per shot: u16 n, n x u16 defect vertex (little-endian), padded to 4 bytes.
  expected.bin  u32 count; per shot: u32 CRC32 (IEEE, zlib.crc32) of the correction output as bytes:
                u16 correction count, then the correction edges as u16 (little-endian).

Batch file (written by `batches`, loaded at the OCM bench base with xsdb `dow -data`):
  u32 count; shot records; u32 count; u32 CRC32 per shot.
  The firmware reads shot_bytes (the records), expected_offset (the second u32 count) from the manifest.

Commands:
  golden  --golden GOLDEN.json [--repeat K] --out DIR    build shots.bin/expected.bin from a golden JSON
          (cases with "defects" and "edges"; the cases are repeated K times in order).
  batches --set DIR [--max-shots 1024] [--max-bytes 98304] --out DIR
          split a set into batch files; writes manifest.json.
  crc     --golden GOLDEN.json       print the per-case CRC32 values (for the check).
  smoke   --set SET [--shots 6] --out DIR  the first N shots as one batch (the smoke gate).
  tcllist --manifest M --dir D         the xsdb batch list for oncore-run.tcl.in.
"""

import argparse
import json
import os
import struct
import sys
import zlib

BATCH_SHOTS_MAX = 1024
BATCH_BYTES_MAX = 98304  # the bench shot buffer (oncore_shots) in the firmware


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
    shots_bin = struct.pack("<I", len(shots)) + records
    expected = struct.pack("<I", len(shots)) + b"".join(
        struct.pack("<I", correction_crc(e)) for e in edges_list
    )
    with open(os.path.join(out_dir, "shots.bin"), "wb") as f:
        f.write(shots_bin)
    with open(os.path.join(out_dir, "expected.bin"), "wb") as f:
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


def read_set(set_dir):
    with open(os.path.join(set_dir, "shots.bin"), "rb") as f:
        data = f.read()
    with open(os.path.join(set_dir, "expected.bin"), "rb") as f:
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
        sys.exit("expected.bin count differs from shots.bin")
    crcs = list(struct.unpack_from("<%dI" % count, expected, 4))
    return data, records, crcs


def cmd_batches(args):
    data, records, crcs = read_set(args.set)
    os.makedirs(args.out, exist_ok=True)
    manifest = []
    start = 0
    while start < len(records):
        shots = 0
        used = 0
        while start + shots < len(records) and shots < args.max_shots:
            _, defects = records[start + shots]
            size = record_bytes(defects)
            # header + records + expected count + expected CRCs must fit the batch buffer
            if 4 + used + size + 4 + 4 * (shots + 1) > args.max_bytes:
                break
            used += size
            shots += 1
        if shots == 0:
            sys.exit("shot %d does not fit a batch of %d bytes" % (start, args.max_bytes))
        first = records[start][0]
        last_end = records[start + shots - 1][0] + record_bytes(records[start + shots - 1][1])
        body = data[first:last_end]
        batch = struct.pack("<I", shots) + body
        batch += struct.pack("<I", shots) + b"".join(
            struct.pack("<I", crcs[start + k]) for k in range(shots)
        )
        name = "batch-%04d.bin" % len(manifest)
        with open(os.path.join(args.out, name), "wb") as f:
            f.write(batch)
        manifest.append(
            {
                "file": name,
                "first_shot": start,
                "shots": shots,
                "shot_bytes": used,
                "expected_offset": 4 + used,
                "bytes": len(batch),
            }
        )
        start += shots
    with open(os.path.join(args.out, "manifest.json"), "w") as f:
        json.dump({"batches": manifest, "total_shots": len(records)}, f, indent=1)
    print("BATCHES count=%d shots=%d out=%s" % (len(manifest), len(records), args.out))


def cmd_crc(args):
    with open(args.golden) as f:
        golden = json.load(f)
    for case in golden["cases"]:
        print("%s crc32=%08x edges=%s" % (case["id"], correction_crc(case["edges"]), case["edges"]))


def cmd_smoke(args):
    """A smoke batch: the first N shots of the set, as one batch file and its manifest. It gates the
    timed batches: its probe, CRCs and bound state are checked before any timing is read."""
    data, records, crcs = read_set(args.set)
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
    manifest = {"batches": [{"file": name, "first_shot": 0, "shots": shots, "shot_bytes": used,
                             "expected_offset": 4 + used, "bytes": len(batch)}],
                "total_shots": shots}
    with open(os.path.join(args.out, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=1)
    print("SMOKE shots=%d out=%s" % (shots, args.out))


def cmd_tcllist(args):
    """The xsdb batch list: one {file shots shot_bytes expected_offset batch} item per batch (batch: manifest index)."""
    with open(args.manifest) as f:
        manifest = json.load(f)
    items = []
    for index, b in enumerate(manifest["batches"]):
        items.append("{%s %d %d %d %d}" % (os.path.join(args.dir, b["file"]), b["shots"], b["shot_bytes"],
                                           b["expected_offset"], index))
    print(" ".join(items))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    g = sub.add_parser("golden")
    g.add_argument("--golden", required=True)
    g.add_argument("--repeat", type=int, default=1)
    g.add_argument("--out", required=True)
    g.set_defaults(func=cmd_golden)
    b = sub.add_parser("batches")
    b.add_argument("--set", required=True)
    b.add_argument("--max-shots", type=int, default=BATCH_SHOTS_MAX)
    b.add_argument("--max-bytes", type=int, default=BATCH_BYTES_MAX)
    b.add_argument("--out", required=True)
    b.set_defaults(func=cmd_batches)
    sm = sub.add_parser("smoke")
    sm.add_argument("--set", required=True)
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
