#!/usr/bin/env python3
"""Latency case file for the rose latency phase, from the first N shots of a Stim set.

One line per shot, the format of session.sh's latency phase (circuit_model.py latency-cases):
  <case id> <host-form request hex> <expected response hex>
Shots the service answers with status 4 are skipped and listed. The host-form request has the destination endpoint and route version zeroed (the router stamps
them); the response is the hosted R5 model's record for that request (round 1). Every response is
checked as in make_expected.py before it is written.

Usage: make_latency_cases.py --set SET --hosted BIN --shots N --out FILE
"""
import argparse
import pathlib
import sys

import make_expected as me
import r5_records as r5


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--set", required=True, type=pathlib.Path)
    ap.add_argument("--hosted", required=True)
    ap.add_argument("--shots", type=int, default=2000)
    ap.add_argument("--out", required=True, type=pathlib.Path)
    a = ap.parse_args(argv)

    cases = me.read_cases(a.set / "cases.defects")[: a.shots]
    edges, virtual = me.load_graph_edges(a.set / "graph.json")
    weights = [w for _, _, w in edges]
    expected = me.read_expected(a.set / "expected.txt")
    requests = {}
    for k, defects in enumerate(cases):
        req = bytearray(r5.build_request(defects))
        requests[f"s{k:06d}"] = bytes(req)
    work = a.out.with_suffix(".requests.txt")
    with open(work, "w") as f:
        for cid, req in requests.items():
            f.write(f"{cid} {req.hex()}\n")
    responses = {}
    me.run_hosted(a.hosted, work, lambda cid, resp: responses.__setitem__(cid, resp))
    lines, skipped = [], []
    for k, defects in enumerate(cases):
        cid = f"s{k:06d}"
        resp = responses[cid]
        if me.check_shot(k, resp, defects, expected[k], edges, virtual, weights)["incomplete"]:
            skipped.append(cid)  # status 4: the service refuses this shot; no correction to time
            continue
        req = bytearray(requests[cid])
        req[32:36] = bytes(4)  # destination endpoint: stamped by the router
        req[40:44] = bytes(4)  # route version: stamped by the router
        if req[r5.ROUND_OFFSET:r5.ROUND_OFFSET + 4] != resp[r5.ROUND_OFFSET:r5.ROUND_OFFSET + 4]:
            raise SystemExit(f"{cid}: request and response rounds differ")
        lines.append(f"{cid} {req.hex()} {resp.hex()}\n")
    a.out.write_text("".join(lines))
    work.unlink()
    print(f"LATENCY_CASES set={a.set} shots={len(lines)} skipped_status4={skipped} out={a.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
