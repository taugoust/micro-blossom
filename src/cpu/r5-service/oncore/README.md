# R5 on-core decode bench (d9): run package

Status: **built and dry-run, not run on rose.** Headline variant: the **plain** d9 mover image
(`session-mover/artifacts-d9.mover.env`, app `a71gbfd3`). Secondary: the offloading mover image
(`artifacts-d9.mover-off.env`, app `0m0gmsac`). The byte-exact check is the on-board per-batch CRC
compare. The r5replay model is not used (§5). Nothing here touched the board, fpgahog, Vivado or rose.

Branch: `perf/r5-oncore-bench` (worktree `/home/theo/.worktrees/microblossom/perf-r5-oncore-bench`),
base a7db502. Span document: `src/cpu/r5-service/oncore/SPAN.md`.

## 1. Span (A72 reference and R5 mapping)

Full file:line table in `src/cpu/r5-service/oncore/SPAN.md`. Summary:

- **A72 number** (REPORT §8, d9 rose; offloading=0, 32-bit bus image): micro-blossom 4a49fb0
  `src/cpu/a72/src/decode.rs`. Headline = from the first `add_defect` (line 169) to the matching readout
  (decoded_time, line 245). Offloading completion (`graph.complete`, 217-243) is inside it on an
  offloading accelerator. "+reset" (247-252) adds the reset and `drain_writes`. Not in the A72:
  correction materialization; result compare (256-258) is outside, as are reset_all (120) and the
  hardware check (103).
- **R5 headline** = `stamp 3 - stamp 0` in `decoder.rs` (`decode_with_workspace`, bench archive): stamp 0
  before the add_defect loop (771), stamp 3 after the readout and the offloading `prematch::complete`
  (894). On the plain image the prematch stamp is zero work: it is the same readout span as the A72.
- **Reported separately, both ways:** matching only (stamp 2 - stamp 0), +materialize (stamp 4 - stamp
  0; the A72 has no materialization), +reset (stamp 5 - stamp 0; A72 "+reset" analogue), pre (decoder
  entry, defect parse, driver begin, primal reset). The C-side request checks of `decode_request`
  (service.c 897-905, 932, 952) are outside the bench span and not measured.
- **Empty shots:** the R5 decoder returns before the accelerator (decoder.rs 734-736); the A72 does one
  `find_obstacle`. The R5 empty row is not comparable.
- Line numbers of `decoder.rs` are of the bench archive's file (the production file with
  `src/cpu/r5-service-rust/oncore-bench.patch` applied).

## 2. Firmware (two variants, both built)

| variant | flake attribute | roots | store path | runtime identity | platform contract | ABI |
|---|---|---|---|---|---|---|
| **plain (headline)** | `microblossom-circuit-level-d9-oncore-r5-service-firmware` | `roots/d9-plain-oncore-firmware` | `/nix/store/jrp4pps06wr3frdwm9d17ca9zz626z7k-microblossom-circuit-level-d9-oncore-r5-service-firmware-0.1.0` | `e3ee4ea9…` | `a200ed40…` | `microblossom-circuit-level-d9-coprocessor-v1` |
| offloading (secondary) | `microblossom-circuit-level-d9-offloading-oncore-r5-service-firmware` | `roots/d9-oncore-firmware` | `/nix/store/mw7w1p8lcvad8ip11w7kx9hfp2dwkldm-microblossom-circuit-level-d9-offloading-oncore-r5-service-firmware-0.1.0` | `1de3eacf…` | `a200ed40…` | `microblossom-circuit-level-d9-offloading-coprocessor-v1` |

- Plain definition `circuit-level-d9-oncore` (flake): the production `circuit-level-d9` with `oncoreBench =
  true`. Offloading definition `circuit-level-d9-offloading-oncore`. Each has the `--cfg oncore_bench`
  decoder patch and the C define `MICROBLOSSOM_ONCORE_BENCH`. The production definitions are unchanged;
  the production check passes (`roots/d9-offloading-production-firmware-check`, pinned archive
  `e256ae51…` matches).
- Sizes (ELF): plain `.text` 0x9fa0, `.rodata` 0x4750, `.bss` 0xb880 (BTCM); offloading `.text` 0xb630,
  `.rodata` 0x48f0, `.bss` 0xc344. Both keep `.correction_table` at 0xfffc0000 (85,934 B).
- Identity vs the image: the plain mover image's bound firmware identity is `7c64fe4b…` (contract
  `a200ed40…`, the same as the bench), so the plain run needs no read-only relaxation. The offloading
  mover image expects identity `cb7877c9…` and contract `4d7eb041…`; the offloading bench loads with
  `R5_FW_OVERRIDE_ALLOW_READONLY_DATA=1` (the existing relaxation for the read-only table).
- Bench (`service.c`, `oncore_run`, from `microblossom_service_step` when `go == 1`): per shot, one call to
  `microblossom_rust_service_decode_window(RPU_ACCELERATOR_BASE, …)` timed with the PMU (`mrc p15 … c9,
  c13`); the Rust stamps (`MICROBLOSSOM_BENCH_STAMPS`, bench archive only) split the call; after the timed
  call the correction (u16 count + edges) is CRC32-checked against the expected value (outside all spans);
  edges are cleared for the next shot. The per-shot status and CRC are not stored: a failing shot is
  counted in `mismatches` / `status_failures` and its index is in `first_bad`.

## 3. Accelerator flags word and the A72 check

- **Plain image (headline): flags `0x0029`** = bit 0 (add-defect vertex), bit 3 (hard-coded weights), bit 5
  (64-bit bus). Evidence: the plain firmware's `HARDWARE_FLAGS` is `0x29` (`decoder.rs:36-42`, verify
  compares equality), and the plain mover run `session-mover/runs/mover-d9-stack-2` (plain identity
  `7c64fe4b…`, override firmware `e4b50df5…`) passed `R5_LOAD`, `BIND`, and six byte-exact decodes with
  `verify_hardware` on the image. The receipts do not print the raw word; the value is the one the verify
  passed. Bit map: `src/fpga/microblossom/MicroBlossomBus.scala:136-140` (bit 5 = `is64bus`).
- **Offloading image: `0x002B`** (adds bit 1, offloading), the same bit 5.
- **A72 d9 image (the 4a49fb0 run): `0x0009`** (`A72_HARDWARE info=240123c0,00000001,04040a01,00090009`:
  flags are bits 32-47 of the second 64-bit word): bits 0 and 3 only, no 64-bit bus, `offloading=0`.
- **Would the A72 binary refuse the plain image? Yes.** `checked_hardware_info` runs first in
  `src/cpu/a72/src/decode.rs:103`; `check_hardware` (`src/cpu/a72/src/binding.rs`) rejects any flags word
  with `IS_64_BUS`. The plain R5 image reports `0x29`, so the A72 binary stops with "accelerator reports
  a 64-bit bus register map". The A72 d9 measurement was on a different (32-bit bus) accelerator build,
  so the A72 number and the plain R5 number are the same span on the same graph, not the same accelerator
  build. The same holds for the offloading image.

## 4. Memory layout (OCM; the correction table is untouched)

| region | address | size | content |
|---|---|---|---|
| correction table (`.correction_table`, read-only) | 0xFFFC0000 - 0xFFFD4FAE | 85,934 B | unchanged |
| bench control block | 0xFFFD5000 | 64 B | magic, go, state, shots, shot_bytes, expected_offset, counters, probe |
| results: 1024 shots x 7 words | 0xFFFD5040 | 28,672 B | pre, solve, readout, prematch, materialize, reset, total (PMU cycles) |
| shot buffer (batch file) | 0xFFFE1000 | <= 98,304 B | `u32 count`; records `u16 n, n x u16` padded to 4 B; `u32 count`; `u32 CRC32` per shot |

- Bench base = first 4 KiB boundary after `__correction_table_end` (run time, from the linker symbol); the
  region is not an ELF section (the R5 image contract allows only the read-only table among allocated
  sections outside TCM). A batch that would not fit below the OCM end is refused. The region ends at
  0xFFFF9000.
- BTCM is full (about 1.1 KB spare on the offloading build), so the batch and results go to OCM. **OCM
  writability by the R5 is not verified on hardware:** `probe_back` (the core copies the host's probe word
  at each batch start) is the on-board check.
- Batch = 1024 shots, bounded by 98,304 B (the packer enforces it).
- Results per batch are read with one `mrd` of `shots x 7` words (the results read was cut from 11 words per
  shot; the mismatch and status counts come from the control block).
- Expected output: CRC32 (IEEE, zlib) over `u16 correction count` then the correction edges (u16 LE).

## 5. Offline validation (r5replay model): not used

The window-aperture trace recorder is not being built (decision: the byte-exact check is the on-board
per-batch CRC compare). The attempt that found the blockers is kept in `src/cpu/r5-service/oncore/oncore_replay.py`:

- The existing offloading trace (`traces/d9-offload.txt`) predates the a7db502 Rust: the first bench decode
  fails at the preparation clear write (write 0x18, from 7395f50), which the trace lacks.
- The r5replay provider model answers DECERR for 0x120, 0x124, 0x158, 0x15c. The bind path reads 0x158
  (`service_read_bound_status`). **This is a model gap, not an image fact:** every rose session on this
  image bound cleanly and read FEATURES (`mover-d9-off-sum-2..5`, `off-stack-2..4`, and the plain
  `mover-d9-stack-2`). The driver counts those reads as read-as-zero.

## 6. Session (rose), dry runs and the run commands

- `session-oncore.sh.new` (this directory): derived from `session-mover/session.sh` through the bind step
  (artifacts, override, preflight, claim, shell, probe, vFPGA partial, R5 load, bind, route), then stage
  `8-oncore`, then the mover tail (EXIT: route teardown, 652nng restore, hw_server kill, claim release).
  Mover stages 8, 8b, 9 and 10 are removed. `HERE` is pinned to `session-mover` (its artifacts, lib and runs).
- Dry runs (no board), golden set `sets/golden6x2048` (12,288 shots, 12 batches):
  - **plain (headline)**: `oncore-plain-dry-1`, exit 0. `FW_OVERRIDE … loading 68b75e9a…, runtime identity
    e3ee4ea9…`; `ONCORE DRY would stream 12288 shots in 12 batches (bench 0xfffd5000, shots 0xfffe1000)`.
  - offloading: `oncore-off-dry-5`, exit 0. Same batch plan.
  Both summaries say the bench is PLANNED only.
- Plain run command (headline; after your approval; not run):

  ```
  cd /home/theo/research/qshell-project/.build/r5-camera-ready && ./rose-queue.sh \
    r5-oncore-bench ARTIFACTS_ENV=/home/theo/research/qshell-project/.build/r5-camera-ready/session-mover/artifacts-d9.mover.env \
    R5_DEBUG=1 R5_DEBUG_HALT=0 R5_FW_OVERRIDE_DIR=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/roots/d9-plain-oncore-firmware \
    ONCORE_SET=<SET_DIR> ONCORE_BATCH_SHOTS=1024 ./session-oncore.sh.new oncore-plain-d9-p1e3-1
  ```

  The override relaxation is not needed for plain (contracts equal). Offloading (secondary) uses
  `ARTIFACTS_ENV=…/artifacts-d9.mover-off.env`, `R5_FW_OVERRIDE_DIR=…/roots/d9-oncore-firmware`, and
  `R5_FW_OVERRIDE_ALLOW_READONLY_DATA=1`.
- `rose-queue.sh` is at `r5-camera-ready/rose-queue.sh` (not `session/`). The words after the directory go to
  `env`, so variables are `VAR=value` words. `<SET_DIR>`: a default-format set (`shots.bin`, `expected.bin`).
  Run one p per session (each session programs the shell and vFPGA and reloads the R5 firmware).
- **Wall time estimate (not measured).** Per batch: `dow -data` (up to 98 KB), control writes, decode (about
  1024 x ~5k cycles at 737 MHz, ~7 ms), and one read of 7,168 result words. Assuming 1-3k words/s for `mrd`
  and ~100 KB/s for `dow`, a batch is roughly 3-10 s, so 50k shots (49 batches) is ~3-8 min of bench time per
  p, plus session bring-up (shell, vFPGA, R5 load, bind: minutes). **Time the first batch on rose before
  committing to 50k shots per p;** if a batch takes more than ~10 s, use 10k shots per p.

## 7. A72 rerun package (`a72-sets-bundle.nix`, root `roots/a72-sets-bundle`)

- The bound A72 bundle (`bvrlwl7w…`, `a72-d9/session`) is a `buildCommand` that copies Image, DTB, the
  accelerator graph, the set files (fixed names) and the tools, then `gen_init_cpio` appends them to the base
  initramfs (`clv6mgyap…`). The sets are read only by the A72's Linux, so a new set needs a new bundle only.
  The vFPGA image, PDI, kernel and DTB do not change.
- The change: set entries come from every subdirectory of `setsDir` (all of its files), not a fixed list.
  `mb-run` already takes `MB_SHARE`, so it needs no change.
- Built and verified against the bound bundle: tool entries identical, base initramfs byte-identical prefix,
  set entries cover the d9 set's files. Builder: `a72-sets-bundle-build.sh`.
- Command (for the Stim sets; not run; the sets are not final):

  ```
  cd /home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench && \
  nix build -L --impure --file ./a72-sets-bundle.nix --out-link roots/a72-stim-d9 \
    --argstr setsDir <STIM_SETS_DIR> --argstr name a72-stim-d9 --option builders ''
  ```

- The A72 session also needs an artifacts env for the new bundle (store path, initramfs sha256 from
  `share/sha256.txt`, set names, per-set `cases`/`expected` sha256). It is not written yet.

## 8. Stim sets: not converted (stopped)

`r5-stim-bench/sets/` was being rewritten while this run was prepared: at 01:02 UTC `p1e-3/expected.txt` was
being regenerated and its `expected.bin` had disappeared; `p5e-3` had no `expected.bin` yet. Per the brief,
item 4 waits. When the sets are final, convert with `oncore_pack.py batches --set <dir>` after checking:
the count (50,000), the graph sha (`9582b1c0…`, 433 vertices), that each `expected.bin` CRC comes from the same
reference edges as the goldens (the A72-format `expected.txt` carries weights only, so the edge check needs
the reference's edge lists), and then dry-run both p on both variants.

## 9. Open risks

1. Offline validation is not done (§5); the first rose batch is the first functional test.
2. OCM writability by the R5 is unverified (probe word).
3. The plain headline's accelerator flags word `0x29` is inferred from the verify pass on
   `mover-d9-stack-2` and from the RTL bit map (§3); the raw word is not in the receipts.
4. The bench firmware is not the mover's production firmware (different identity; the offloading variant
   also has the read-only table). The session marks the run `ACCEPTANCE DEBUG`, not PASS.
5. The A72 binary refuses both mover images (IS_64_BUS), so the A72 number is a span comparison (§3).
6. The brief's `mz2ryyrx…` (offloading qshell app) is not what `image-off` points to (`0m0gmsac…`).
7. Empty-shot row not comparable (§1).
8. Production runtime identity on this branch differs from a7db502's (`service.c` is an identity input).

## 10. Commits

Branch `perf/r5-oncore-bench`. The commit messages carry "(WIP build)" labels from the iteration; the
history was not rewritten (no rebase).
