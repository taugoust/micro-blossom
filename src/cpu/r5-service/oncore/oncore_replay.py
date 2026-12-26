#!/usr/bin/env python3
"""Offline run of the on-core decode bench in the r5replay model.

The bench firmware (ELF) runs on the r5svc/r5prof model (Unicorn, the offloading provider model).
A batch file (oncore_pack.py) is written into the bench region in OCM, the control words are set
and one microblossom_service_step call runs the whole batch. The accelerator accesses of the
decodes are replayed from a trace recorded on the hosted accelerator, one trace entry per shot in
shot order; any access that differs from the trace stops the run. The output is one BATCH line per
batch in the same format the xsdb run prints, so oncore_parse.py checks both the same way.

  oncore_replay.py ELF TRACE GOLDEN BATCH_DIR --tools TOOLS_DIR --log OUT.log

The provider model is checked for accesses inside the bench call: there must be none (the bench
loop and its timed spans touch only the accelerator window).
"""

import argparse
import json
import os
import re
import struct
import sys


def load_tools(path):
    sys.path.insert(0, path)
    import r5svc  # noqa: E402
    import r5prof  # noqa: E402
    return r5svc, r5prof


def bench_base_from_map(map_path):
    pattern = re.compile(r"^\s*(0x[0-9a-fA-F]+)\s+__correction_table_end = \.")
    with open(map_path) as f:
        for line in f:
            m = pattern.match(line)
            if m:
                end = int(m.group(1), 16)
                return (end + 0xFFF) & ~0xFFF
    raise SystemExit("__correction_table_end not in the link map")


def parse_batch(data):
    shots = struct.unpack_from("<I", data, 0)[0]
    records = []
    offset = 4
    for _ in range(shots):
        n = struct.unpack_from("<H", data, offset)[0]
        records.append(list(struct.unpack_from("<%dH" % n, data, offset + 2)))
        offset += (2 + 2 * n + 3) & ~3
    shot_bytes = offset - 4
    expected_offset = offset
    if struct.unpack_from("<I", data, expected_offset)[0] != shots:
        raise SystemExit("batch expected count differs from the shot count")
    return shots, records, shot_bytes, expected_offset


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf")
    ap.add_argument("trace")
    ap.add_argument("golden")
    ap.add_argument("batch_dir")
    ap.add_argument("--tools", required=True, help="r5-decode-compute/tools (r5svc.py, r5prof.py)")
    ap.add_argument("--map", default="", help="link map of the ELF (default: r5.map next to it)")
    ap.add_argument("--log", required=True)
    ap.add_argument("--max-batches", type=int, default=0)
    args = ap.parse_args()

    r5svc, r5prof = load_tools(args.tools)
    map_path = args.map or os.path.join(os.path.dirname(os.path.abspath(args.elf)), "r5.map")
    base = bench_base_from_map(map_path)
    shot_base = base + 0xC000
    control = base
    results_base = base + 64

    with open(args.golden) as f:
        golden = json.load(f)
    name_of = {tuple(c["defects"]): c["id"] for c in golden["cases"]}
    traces = {name: ops for name, ops, _ in r5prof.parse_trace(args.trace)}

    provider_log = []

    class BenchEmulator(r5svc.ServiceEmulator):
        # The provider callbacks are bound when the emulator is constructed, so the logging
        # overrides must be in place before the base constructor runs.
        def _prov_read(self, uc, offset, size, data=None):
            provider_log.append(self.clock)
            return super()._prov_read(uc, offset, size, data)

        def _prov_write(self, uc, offset, size, value, user=None):
            provider_log.append(self.clock)
            return super()._prov_write(uc, offset, size, value, user)

    model = r5prof.Model(8, 144, 144, 8)
    emu = BenchEmulator(args.elf, model, 285)
    emu.debug_stack = False
    RUNTIME, FIRMWARE = 0x7F008000, 0x7F009000
    emu.uc.mem_write(RUNTIME, b"\0" * 256)
    emu.uc.mem_write(FIRMWARE, struct.pack("<HH8I", 1, 1, *range(1, 9)))
    emu.call("cyt_provider_install_r5_transport", [])
    if "microblossom_service_runtime_init" in emu.objects:
        emu.call("microblossom_service_runtime_init", [RUNTIME])
    for _ in range(4):
        emu.call("microblossom_service_step", [RUNTIME, FIRMWARE])
    provider_log.clear()

    batches = sorted(f for f in os.listdir(args.batch_dir) if f.startswith("batch-") and f.endswith(".bin"))
    if args.max_batches:
        batches = batches[: args.max_batches]
    total_shots = 0
    with open(args.log, "w") as log:
        for index, name in enumerate(batches):
            with open(os.path.join(args.batch_dir, name), "rb") as f:
                data = f.read()
            shots, records, shot_bytes, expected_offset = parse_batch(data)
            names = []
            for defects in records:
                key = tuple(defects)
                if key not in name_of:
                    raise SystemExit(f"{name}: shot {defects} is not a golden case")
                names.append(name_of[key])
            ops = []
            for case in names:
                ops.extend(traces[case])
            emu.uc.mem_write(shot_base, data)
            probe = 0x5A000000 + index
            emu.uc.mem_write(control + 12, struct.pack("<I", shots))
            emu.uc.mem_write(control + 16, struct.pack("<I", shot_bytes))
            emu.uc.mem_write(control + 20, struct.pack("<I", expected_offset))
            emu.uc.mem_write(control + 36, struct.pack("<I", probe))
            emu.uc.mem_write(control + 4, struct.pack("<I", 1))
            emu.rx_packet = None
            emu.rx_popped = False
            emu.trace, emu.trace_pos, emu.pending_high = ops, 0, None
            provider_log.clear()
            emu.call("microblossom_service_step", [RUNTIME, FIRMWARE])
            if emu.trace_pos != len(ops):
                raise SystemExit(f"{name}: replay consumed {emu.trace_pos}/{len(ops)} accelerator ops")
            if provider_log:
                raise SystemExit(f"{name}: {len(provider_log)} provider accesses inside the bench call")
            ctl = struct.unpack("<16I", bytes(emu.uc.mem_read(control, 64)))
            words = struct.unpack("<%dI" % (shots * 11), bytes(emu.uc.mem_read(results_base, shots * 44)))
            log.write(
                "BATCH %d state=%d shots=%d mismatches=%d status_failures=%d first_bad=%d "
                "probe=%d probe_back=%d pmu_start=%d pmu_end=%d words=%s\n"
                % (index, ctl[2], shots, ctl[6], ctl[7], ctl[8], probe, ctl[10], ctl[11], ctl[12],
                   ",".join(str(w) for w in words))
            )
            total_shots += shots
            print("batch %d: shots=%d mismatches=%d status_failures=%d accelerator_ops=%d"
                  % (index, shots, ctl[6], ctl[7], len(ops)), flush=True)
    print("REPLAY shots=%d batches=%d log=%s" % (total_shots, len(batches), args.log))


if __name__ == "__main__":
    main()
