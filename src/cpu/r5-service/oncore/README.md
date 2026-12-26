# R5 on-core decode bench (d9): run package

Status: **built and dry-run, not run on rose.** Headline: **plain** R5 (non-offloading, direct window) on the
plain d9 mover image (`session-mover/artifacts-d9.mover.env`, app `a71gbfd3`), against the **A72 d9
non-offloading** image, same graph, same span. Secondary: R5 offloading (`artifacts-d9.mover-off.env`,
app `0m0gmsac`) against a new A72 d9 offloading image (being prepared by another worker).
The byte-exact check is the on-board per-batch CRC compare. The r5replay model is not used (§5).
Nothing here touched the board, fpgahog, Vivado or rose.

Branch `perf/r5-oncore-bench` (worktree `/home/theo/.worktrees/microblossom/perf-r5-oncore-bench`), base a7db502.
Span document: `src/cpu/r5-service/oncore/SPAN.md`. This README is also `src/cpu/r5-service/oncore/README.md`.

## 1. Span (A72 reference and R5 mapping)

Full file:line table in `SPAN.md`. Summary:

- **A72 number** (REPORT §8, d9 rose; offloading=0, 32-bit bus image): micro-blossom 4a49fb0
  `src/cpu/a72/src/decode.rs`. Headline = first `add_defect` (line 169) to the matching readout
  (decoded_time, line 245). Offloading completion (`graph.complete`, 217-243) is inside it on an offloading
  accelerator. "+reset" (247-252) adds the reset and `drain_writes`. Outside the timer: correction
  materialization (never on the A72), result compare (256-258), reset_all (120), hardware check (103).
- **R5 headline** = `stamp 3 - stamp 0` in `decoder.rs` (`decode_with_workspace`, bench archive): stamp 0
  before the add_defect loop (771), stamp 3 after the readout and `prematch::complete` (894). On the plain
  image `prematch::complete` is not compiled in (offloading feature only), so the headline is load + solve +
  readout, the same work as the A72.
- **Reported separately, both ways:** matching only (stamp 2 - stamp 0), +materialize (stamp 4 - stamp 0;
  the A72 has no materialization), +reset (stamp 5 - stamp 0; the A72 "+reset" analogue), pre (decoder
  entry, defect parse, driver begin, primal reset). The C-side request checks of `decode_request`
  (service.c 897-905, 932, 952) are outside the bench span and not measured.
- **Empty shots:** the R5 decoder returns before the accelerator (decoder.rs 734-736); the A72 does one
  `find_obstacle`. The R5 empty row is not comparable.
- `decoder.rs` line numbers are of the bench archive's file (production file + `oncore-bench.patch`).

## 2. Firmware (two variants, both built)

| variant | flake attribute | roots | runtime identity | ABI | `.text` / `.bss` |
|---|---|---|---|---|---|
| **plain (headline)** | `microblossom-circuit-level-d9-oncore-r5-service-firmware` | `roots/d9-plain-oncore-firmware` (`/nix/store/cr4ba56w1j25kigajwycns5wk5vmcgrp-…`) | `b7836daf…` | `microblossom-circuit-level-d9-coprocessor-v1` | 0x9fa8 / 0xb880 |
| offloading (secondary) | `microblossom-circuit-level-d9-offloading-oncore-r5-service-firmware` | `roots/d9-oncore-firmware` (`/nix/store/9br7xrrhds6danp30jq9rmdzc95sv2a4-…`) | `45c05634…` | `microblossom-circuit-level-d9-offloading-coprocessor-v1` | 0xb630 / 0xc344 |

- Both: platform contract `a200ed40…`; `.correction_table` at 0xfffc0000 (85,934 B), unchanged.
- Plain definition `circuit-level-d9-oncore` = production `circuit-level-d9` + `oncoreBench = true`; offloading
  `circuit-level-d9-offloading-oncore` likewise. The bench is the `--cfg oncore_bench` decoder patch
  (`src/cpu/r5-service-rust/oncore-bench.patch`) and `MICROBLOSSOM_ONCORE_BENCH`. Production definitions are
  unchanged; the production offloading firmware builds with its pinned archive (`roots/d9-offloading-production-firmware-check`).
- Identity vs images: the plain mover image's bound firmware identity is `7c64fe4b…` (contract `a200ed40…`,
  same as the bench), so the plain run needs no read-only relaxation. The offloading mover image expects
  `cb7877c9…` / contract `4d7eb041…`; the offloading bench loads with `R5_FW_OVERRIDE_ALLOW_READONLY_DATA=1`.
- Bench (`service.c`, `oncore_run`, from `microblossom_service_step` when `go == 1`): per shot, one call to
  `microblossom_rust_service_decode_window(RPU_ACCELERATOR_BASE, …)` timed with the PMU (`mrc p15 … c9, c13`);
  the Rust stamps split the call; after the timed call the correction is CRC32-checked (outside all spans) and
  its edges cleared. Failing shots are counted (`mismatches`, `status_failures`, `first_bad`).

## 3. Accelerator flags word, the A72 check, and the bus width

- **Plain image (headline): flags `0x0029`** (bit 0 add-defect vertex, bit 3 hard-coded weights, bit 5 64-bit
  bus). Evidence: the plain firmware's `HARDWARE_FLAGS` is `0x29` (`decoder.rs:36-42`; `verify_hardware` requires
  equality), and the plain mover run `session-mover/runs/mover-d9-stack-2` passed `R5_LOAD`, `BIND`, and six
  byte-exact decodes on the image (`verify_hardware` passed). The receipts do not print the raw word; the value
  is the one verify passed. Bit map: `src/fpga/microblossom/MicroBlossomBus.scala:136-140` (bit 5 = `is64bus`).
- **Offloading image: `0x002B`** (adds bit 1). Same bit 5.
- **A72 d9 image (4a49fb0 run): `0x0009`** (`A72_HARDWARE info=240123c0,00000001,04040a01,00090009`; flags are
  bits 32-47 of the second 64-bit word): bits 0 and 3, no 64-bit bus, `offloading=0`.
- **Would the A72 binary refuse the plain image? Yes.** `checked_hardware_info` is the first hardware step
  (`src/cpu/a72/src/decode.rs:103`), and `check_hardware` (`src/cpu/a72/src/binding.rs`) rejects `IS_64_BUS`.
  The plain R5 image reports `0x29` (bit 5), so the stock A72 binary stops with "accelerator reports a 64-bit bus
  register map". The A72 d9 measurement was on a 32-bit-bus accelerator build. So the headline is the same span on
  the same graph and the same non-offloading design, but **not the same bus width**: this is the 64-bit vs 32-bit
  effect the access counts (§4) show.

## 4. Accelerator accesses per decode (both cores)

What is counted:

- **R5:** `operations`, the decoder's count of accelerator operations: one per 64-bit window read (`read64`, an
  LDRD pair) and one per window write (`write64`; one 32-bit store, since the high word is never written). It is
  returned per shot (`ops` word). The preparation's operations (verify and reset, first decode after a reset) are
  not counted: the decoder clears the count after them (`decoder.rs:740`). Source: `src/cpu/r5-service-rust/src/decoder.rs` (`account_operation`, lines
  186-190; `read64` 194; `write64` 215).
- **A72:** `reads` and `writes` on `A72_CASE`, the 32-bit MMIO accesses through `CountingWindow` (`read32` /
  `write32` counted at `src/cpu/a72/src/mmio.rs:216-241`). A 64-bit register is two 32-bit accesses (`read64_words`,
  `write64_words`), so a 64-bit register op costs the A72 two reads (and two writes for a 64-bit value). The A72
  prints `reads=`/`writes=` per decode on the first pass of `decode` (one `A72_CASE` line per syndrome;
  `src/cpu/a72/src/decode.rs:200-206`). For a Stim set this is one line per shot (50,000 lines), so the per-shot
  counts exist once the A72 runs that set. Current data: the six goldens (REPORT §8): A72 reads/writes per
  case empty 4/3, singleton-smoke 8/7, singleton-non-smoke 8/7, direct-pair 8/9, four-defect 20/19,
  tie 12/12; mean 10.0/9.5 (19.5 accesses). The R5 plain numbers come from the bench (`ops`).

Report format (from `oncore_parse.py`, per p): **R5 ops per decode, p50 and mean** (plus p99 and max), next to the
A72 per-decode `reads`/`writes` p50 and mean (from the A72 `A72_CASE` lines of the same set) and the A72 total.
The 64-bit vs 32-bit effect appears as: R5 ops (64-bit accesses) against A72 32-bit accesses (about 2x for reads).

## 5. Offline validation (r5replay model): not used

The window-aperture trace recorder is not being built. The byte-exact check is the on-board per-batch CRC compare.
The blockers found are in `oncore_replay.py`:

- The existing offloading trace (`traces/d9-offload.txt`) predates the a7db502 Rust: the first bench decode fails
  at the preparation clear write (write 0x18, from 7395f50), which the trace lacks.
- The r5replay provider model answers DECERR for 0x120, 0x124, 0x158, 0x15c. **This is a model gap, not an image
  fact:** every rose session on this image bound cleanly and read FEATURES (`mover-d9-off-sum-2..5`,
  `off-stack-2..4`, plain `mover-d9-stack-2`). The driver counts those reads as read-as-zero.

## 6. Smoke gates, session and dry runs

- `session-oncore.sh.new` (this directory) is **generated** by `src/cpu/r5-service/oncore/make_session.py` from
  `session-mover/session.sh`: the mover session through the bind step (artifacts, override, preflight, claim,
  shell, probe, vFPGA partial, R5 load, bind, route), then stage `8-oncore`, then the mover tail (EXIT: route
  teardown, 652nng restore, hw_server kill, claim release). Mover stages 8, 8b, 9, 10 are replaced.
- Stage 8-oncore, in order, before any timing is read:
  1. **Bind gate:** `receipts/bind.log` must show `binding_state=1`, `healthy=1`, `fault=0`. It is copied to
     `oncore/bind/bind.log` (with `provider.json`). This is the bind's provider state; a 0x158 read that faulted
     would leave the provider unbound, so this is the record of the bind's read.
  2. **Smoke gate:** a smoke batch of 6 shots (the goldens; `ONCORE_SMOKE_SHOTS`) runs through the bench. The
     parser fails the stage if the **OCM probe** does not read back (`probe_back` vs `probe`, per batch: the batch
     is named), any shot fails its CRC or status, or the result words are short. The timed batches run only after
     the smoke gate passed.
  3. **Timed batches:** `ONCORE_BATCH_SHOTS` (default 1024), then the parser output (`oncore/summary.json`:
     phases, and accelerator ops per decode).
- Dry runs (no board), golden set `sets/golden6x2048` (12,288 shots, 12 batches), exit 0 both:
  - **plain (headline)**: `plain-dry-3`: `ONCORE DRY smoke gate (6 shots), then 12288 shots in 12 batches`; the
    loaded identity is `b7836daf…`.
  - offloading: `off-dry-3`, same plan, identity `45c05634…`.
  Both are PLANNED only: the dry run does not decode, so no bind receipt, smoke result or timing exists yet.
- Plain run command (after your approval; not run):

  ```
  cd /home/theo/research/qshell-project/.build/r5-camera-ready && ./rose-queue.sh \
    r5-oncore-bench ARTIFACTS_ENV=/home/theo/research/qshell-project/.build/r5-camera-ready/session-mover/artifacts-d9.mover.env \
    R5_DEBUG=1 R5_DEBUG_HALT=0 R5_FW_OVERRIDE_DIR=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/roots/d9-plain-oncore-firmware \
    ONCORE_SET=<SET_DIR> ONCORE_BATCH_SHOTS=1024 ONCORE_SMOKE_SHOTS=6 ./session-oncore.sh.new oncore-plain-d9-p1e3-1
  ```

  Offloading (secondary): `ARTIFACTS_ENV=…/artifacts-d9.mover-off.env`, `R5_FW_OVERRIDE_DIR=…/roots/d9-oncore-firmware`,
  and `R5_FW_OVERRIDE_ALLOW_READONLY_DATA=1`.
- `rose-queue.sh` is at `r5-camera-ready/rose-queue.sh` (not `session/`). Words after the directory go to `env`,
  so variables are `VAR=value` words. `<SET_DIR>`: a default-format set (`shots.bin`, `expected.bin`). One p per session.
- Not exercised: the non-dry path (bind gate, smoke gate, xsdb). Only the parser (synthetic logs: a clean run
  passes; a bad probe fails batch 4 by name; a short batch fails) and the dry-run plan were run.

## 7. Memory layout (OCM; the correction table is untouched)

| region | address | size | content |
|---|---|---|---|
| correction table (`.correction_table`, read-only) | 0xFFFC0000 - 0xFFFD4FAE | 85,934 B | unchanged |
| bench control block | 0xFFFD5000 | 64 B | magic, go, state, shots, shot_bytes, expected_offset, counters, probe |
| results: 1024 shots x 8 words | 0xFFFD5040 | 32,768 B | pre, solve, readout, prematch, materialize, reset, total, ops |
| shot buffer (batch file) | 0xFFFE1000 | <= 98,304 B | `u32 count`; records `u16 n, n x u16` padded to 4 B; `u32 count`; `u32 CRC32` per shot |

- Bench base = first 4 KiB boundary after `__correction_table_end` (run time); the region is not an ELF section
  (the R5 image contract allows only the read-only table among allocated sections outside TCM). A batch that
  would not fit below the OCM end is refused. The region ends at 0xFFFF9000.
- BTCM is full (about 1.1 KB spare on the offloading build), so batches and results go to OCM. **OCM writability by
  the R5 is not verified on hardware;** the probe (§6, smoke gate) is the on-board check.
- One `mrd` reads `shots x 8` result words per batch (the results read was cut from 11 to 8 words per shot; the
  per-shot CRC and status are not stored, their failures are counted in the control block).
- Expected output: CRC32 (IEEE, zlib) over `u16 correction count` then the correction edges (u16 LE).

## 8. Stim sets: not converted (stopped)

At 01:11 UTC `r5-stim-bench/sets/p1e-3` had an `expected.bin` again (01:09) but its `expected.txt` was still being
written, and `p5e-3` had no `expected.bin` (expected.txt at 01:09). The sets are not final, so per the brief item 4
waits. When they are, convert with `oncore_pack.py batches --set <dir>`, after checking: the counts (50,000), the
graph sha (`9582b1c0…`, 433 vertices), that each `expected.bin` CRC comes from the same reference edges as the
goldens (the A72-format `expected.txt` carries weights only, so the edge check needs the reference's edge lists),
and then dry-run both p on both variants, and give the `a72-sets-bundle.nix` command and the A72 artifacts env.

## 9. A72 rerun package (`a72-sets-bundle.nix`, `roots/a72-sets-bundle`)

- The bound A72 bundle copies Image, DTB, the accelerator graph, the set files (fixed names) and the tools, then
  `gen_init_cpio` appends them to the base initramfs. Sets are read only by the A72's Linux: a new set needs a new
  bundle only (no FPGA, PDI, kernel or DTB rebuild). The change: set entries come from every subdirectory of
  `setsDir`. `mb-run` takes `MB_SHARE`, so it is unchanged. Built and checked against the bound bundle (tool entries
  identical, base initramfs prefix identical).
- Command (for the Stim sets; not run):

  ```
  cd /home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench && \
  nix build -L --impure --file ./a72-sets-bundle.nix --out-link roots/a72-stim-d9 \
    --argstr setsDir <STIM_SETS_DIR> --argstr name a72-stim-d9 --option builders ''
  ```

- The A72 session also needs an artifacts env for the new bundle (store path, initramfs sha256 from
  `share/sha256.txt`, set names, per-set `cases`/`expected` sha256). Not written yet.

## 10. Open risks

1. No rose run yet. The first functional test is the smoke gate on rose.
2. OCM writability by the R5 is unverified (probe, smoke gate).
3. The plain headline flags word `0x29` is inferred from the verify pass on `mover-d9-stack-2` and the RTL bit map;
   the raw word is not in the receipts.
4. The bench firmware is not the mover's production firmware (different identity). The session marks the run
   `ACCEPTANCE DEBUG`, not PASS.
5. The stock A72 binary refuses both mover images (IS_64_BUS): the A72 number is the same span on a different bus
   width (§3, §4).
6. Empty-shot row not comparable (§1).
7. Production runtime identity on this branch differs from a7db502's (`service.c` is an identity input).
8. The non-dry stage 8 path is untested (no board); the parser and the dry plan are tested.
