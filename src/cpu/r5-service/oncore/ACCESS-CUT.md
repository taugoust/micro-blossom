# On-core bench: accelerator access cut (levers 12 and 13)

Scope: the plain on-core bench (`circuit-level-d9-oncore`, `oncore_bench`). The default lever stays 10; the production
build and the A72 build are unchanged.

## 1. Accesses per decode at lever 10

First 2,048 shots of each Stim set (`sets/stim-p{1e-3,5e-3}`), software accelerator, one decode per shot. Counts are
per non-empty decode (the preparation is excluded, as the firmware's operation count excludes it). Counter:
`shot_trace_lever` (r5-decode-compute tools) and `count_accesses.py`; the printed decoder operation count matches
the classified count on every shot.

| type | p1e-3 mean | p1e-3 p50 | p5e-3 mean | p5e-3 p50 |
|---|---:|---:|---:|---:|
| readout high (0x030, every find) | 3.21 | 3 | 18.58 | 18 |
| readout low (0x028, conflicts only at lever 1+) | 3.19 | 3 | 18.11 | 17 |
| add_defect (instruction write) | 5.69 | 6 | 25.40 | 25 |
| set_speed (instruction write) | 6.43 | 6 | 43.87 | 41 |
| set_blossom (instruction write) | 0.07 | 0 | 2.70 | 0 |
| reset (instruction write, end of decode) | 1.00 | 1 | 1.00 | 1 |
| max growth (0x020, cached per decode) | 1.00 | 1 | 1.03 | 1 |
| clear of accumulated growth (0x018) | 0 | 0 | 0 | 0 |
| **ops per decode (mean / p50)** | **20.59** | **20** | **110.69** | **105** |

Empty shots (no accelerator access): 128 of 2,048 at p1e-3, none at p5e-3. Reads total 6.4 (p1e-3) and 36.7 (p5e-3)
per decode; writes 14.2 and 74.0.

## 2. A72 decode loop against the R5 (same graph, same decodes)

The A72 (`src/cpu/a72/src/decode.rs` 150-262, `binding.rs` 198-209, `embedded/src/dual_driver.rs`) runs the same primal
and dual code through a 32-bit window. Per find it issues 4 x `read32` of the obstacle, 1 x `write32` of the maximum
growth (`find_conflict` has no cache), and 1 x `write32` clear after the reads. add_defect, set_speed, set_blossom
and the end-of-decode reset are one write each. An empty syndrome still runs one find.

Model of the A72 counts from the same traces (`a72_model.py`):

| | R5 lever 10 (64-bit reads, one 64-bit write each) | A72 (32-bit) |
|---|---|---|
| p5e-3 reads per decode | 36.7 LDRD (2 AXI transactions each, 73.4 total) | 74.3 |
| p5e-3 writes per decode | 74.0 | 110.1 |
| p1e-3 reads per decode | 6.4 LDRD (12.8 total) | 12.3 |
| p1e-3 writes per decode | 14.2 | 18.6 |

**Accesses the R5 does that the A72 does not** (decode path):
- the clear of the accumulated growth before a decode's final reset, when the accumulated total reaches 0x1000
  (`clear_accumulated_growth(false)`; not counted in ops; no occurrence in the 2,048 shots of either set);
- the verify (2 reads) and the clear and reset of the preparation, once per accelerator (the A72 does this once per
  process, `checked_hardware_info` and `reset_all`).

**Places where the R5 reads more than the A72:** none per find. A production-order readout (lever 0) reads the same
four 32-bit words as the A72 (two LDRD). At lever 1 and up the R5 skips the low word unless a conflict uses it.

**Places where the R5 reads or writes less than the A72:**
- no maximum-growth write per find (the R5 caches it per decode: 1.03 writes per decode, the A72 one per find);
- no clear write per find at lever 2 and up (keep growth);
- the low word is skipped without a conflict (lever 1), and the final readout's reads are skipped when no node grows
  (lever 8/16);
- an empty syndrome costs the R5 nothing; the A72 runs one find and a reset.

## 3. Candidates

- **Same-speed set_speed (lever 12, feature 64): built.** `PrimalNodes::set_speed` does not issue a write whose speed
  the node already has in the primal's state (`BENCH_SKIP_SAME_SPEED`, `oncore-bench-primal.patch`). The accelerator
  state a set_speed writes is the speed of the node's vertices (`VertexPostExecuteState.scala`: `after.speed :=
  instruction.speed` when `before.node === field1`, no other field). The primal's state equals the accelerator's: a
  defect starts at Grow (add_defect sets Grow), a blossom starts at Grow (its set_blossom sets Grow), and only
  `set_speed` changes a node's speed in the primal. Removed: 5.4 writes per decode at p5e-3, 0.25 at p1e-3.
- **Dead set_speed (a later write to the same node before any readout):** 2.4 writes per decode at p5e-3, 0.11 at
  p1e-3. Not built: it needs a pending-write buffer flushed before every other access.
- **LDM or LDRD for the readout:** not a gain. The window is a 32-bit AXI4-Lite path (the probe: an LDRD is two
  transactions of about 92 cycles), and the window does not serve bursts (`decoder.rs`, the `window` module; the
  r5replay model stops a load-multiple whose 64-bit beats read unmapped registers, `R5REPLAY.md` rt-01). The readout is already one LDRD
  per word.
- **Write-to-read DSB:** roughly one per readout (about 18 per decode at p5e-3, estimated, not measured), 139 cycles
  each over a posted store (209 against 70 cycles, from the task's cost figures). Not changed: the DSB is the ordering of the device window (`PROBE.md` section 2), and removing it needs
  hardware evidence this change does not have.

## 4. Levers 11, 12 and 13

| id | feature | meaning |
|---:|---:|---|
| 10 | 19 | 1 + 2 + 16: the plain bench default (`oncoreDefaultLever = 10`, `MICROBLOSSOM_ONCORE_DEFAULT_LEVER`) |
| 11 | 51 | 19 + 32: the final-readout skip check starts once half the defects are resolved (kept, not adopted) |
| 12 | 64 | do not write a set_speed whose speed the node already has (primal `set_speed`) |
| 13 | 83 | lever 10 with feature 64 (19 + 64) |

Feature 64 is built in three ways:

- **Fixed lever 10 (`circuit-level-d9-oncore-lever10`, the plain head of 5af670d):** the mask is 19, so the skip
  predicate (`bench_skip_same_speed`, a constant `false`) folds away. The image has no skip code. Its cycles equal
  5af670d's lever 10 exactly (r5replay, p5e-3: solve 26,364, headline 28,186; the same as
  `afbpawp2ny50ybm823jxjyvw12wlpw9d`).
- **Fixed lever 13 (`circuit-level-d9-oncore-lever13`, `oncoreFixedLever = { id = 13; mask = 83; }`):** the same
  build with the mask 83, so the skip predicate is `true`. It refuses every other lever id.
- **Runtime lever (`circuit-level-d9-oncore`, `circuit-level-d9-oncore-skip-same`):** the plain runtime image has no
  skip code (`MICROBLOSSOM_ONCORE_NO_SKIP_SAME`, levers 12 and 13 refused). The `skip-same` image has it behind the
  Rust cfg `oncore_skip_same_speed`, so lever 13 works from the batch's lever word.

Why the cfg and the fixed mask: a runtime check in `set_speed` costs the other levers about 60 cycles per shot at
p5e-3 (r5replay: `temporary_match_with_link` 1,956 -> 2,017 cycles per shot, the inlined static read and branch). The
fixed mask removes that cost from the lever-10 image.

## 5. Gates

Commit 48fdb48 (fixed-lever merge) and its tip:

- Host lever gate (`oncore-lever-gate.nix`, six goldens): PASS at levers 0-11 and 12-13 with the skip-cfg library;
  the fixed lever-10 library equals lever 10 (operation counts included), the fixed lever-13 library equals lever 13 in
  edges and trace shape.
- adv gate (`mover/adv-gate.sh`, `PERSIST=1`, `--rounds 1`): the plain runtime image passed 16 of 16 with the lever-0
  request trace (`d9-bind`). A fixed image runs its own lever on the request path, so its check uses the matching
  request trace with `OPS_ONLY=1` (the operation count differs; the gate90 check of each case is the pass condition):
  fixed lever 10 with `d9-bind-lever10.txt`, fixed lever 13 with the request trace of the fixed-13 library
  (`tools/trace_mmio_lever`, preparation prefix stripped by `tools/strip_prep.py`). Results: fixed lever 10 ADV GATES
  PASS (16 of 16 ops-only), fixed lever 13 ADV GATES PASS (16 of 16 ops-only).
- Stim replays, 2,048 shots, two batches each of `batches-plain` at p1e-3 and p5e-3, profile on: 0 mismatches and 0
  status failures on every run (below).
- Offloading on-core image (`circuit-level-d9-offloading-oncore`, no skip code): host gate PASS at levers 0-11 and
  12-13 with the offloading library and the skip cfg. The image refuses levers 4, 8, 16 (its skip-final and defer code
  is not built), so lever 10 and lever 13 are refused there; feature 64 alone (lever 12) would apply, but this image
  does not carry it. Replays at lever 0, 2,048 shots: 0 mismatches at p1e-3 and at p5e-3. The hosted model
  (`oncore_model.c` on the production offloading model library, 50,000 shots per set) is byte-identical to
  `model-offloading.bin` at p1e-3 and at p5e-3.
- RTL co-sim (lever 13 against lever 0, p1e-3, 2,048 Stim shots): 2,354 identical, 0 differ (section 8).

Replay results (mismatches / status failures per run):

| image | lever | p1e-3 | p5e-3 |
|---|---:|---|---|
| plain runtime (`roots/oncore-plain-nodecheck-acc`) | 10 | 0 / 0 | 0 / 0 |
| `skip-same` runtime (`roots/oncore-skip-same-acc`) | 13 | 0 / 0 | 0 / 0 |
| fixed lever 10 (`roots/fixed10-nodecheck-acc`) | 10 | 0 / 0 | 0 / 0 |
| fixed lever 13 (`roots/fixed13-skip-acc`) | 13 | 0 / 0 | 0 / 0 |

## 6. Projection (r5replay, 2,048 shots, cycles)

r5replay (Unicorn, `replay2048.sh`, the same traces and batches for every row). The headline is solve + readout +
prematch, p50 and mean; the rose figures (6.69 / 36.91 us for the fixed lever-10 head, 5af670d) are the parent's.

| build | lever | p5e-3 solve p50 | p5e-3 headline p50 | p1e-3 headline p50 |
|---|---:|---:|---:|---:|
| b2eee1e | 10 | 28,859 | 30,608 | |
| a4ed2e4 (check always on) | 10 | 29,826 | 31,573 | |
| a4ed2e4 (check always on) | 13 | 28,878 | 30,714 | |
| 99ddb7c | 10 | 27,477 | 29,293 | 5,408 |
| merged, check always on (4691980) | 10 | 27,547 | 29,338 | |
| merged, skip-same runtime (346c422 and later) | 13 | 26,652 | 28,461 | 5,401 |
| 5af670d fixed lever 10 (replayed, `fw-5af670d-lever10`) | 10 | 26,364 | 28,186 | |
| merged fixed lever 10 (`fixed10`) | 10 | 26,364 | 28,186 | 5,161 |
| merged fixed lever 13 (`fixed13`) | 13 | 25,483 | 27,323 | 5,181 |

Lever 13 against lever 10 on the fixed-lever base (the bar: at least 150 cycles at p5e-3):

- p5e-3: headline -863 cycles (solve -881). Passes.
- p1e-3: headline +20 cycles (solve +20). No gain at p1e-3.

Projection at 737 MHz (1 us = 737 cycles):

- Model: p5e-3 36.91 us - 863/737 = 35.74 us; p1e-3 6.69 us + 20/737 = 6.72 us.
- Rose-calibrated (the parent's rule: rose gave about one sixth of the model gain): p5e-3 about 36.71 us
  (-0.20 us); p1e-3 about 6.69 us (no gain).

The rose measurement of the runtime lever 13 on a4ed2e4 gave about one sixth of the model gain as well. The model
gain is an upper bound.

## 7. Notes on the r5replay model

- The a4ed2e4 lever-10 slowdown against b2eee1e (967 solve cycles) is in `microblossom_rust_service_decode_window`
  (the inlined decode loop): the always-on check changed the inlining of the decode loop. The 99ddb7c base has no such
  slowdown; the fixed mask folds the check out.
- r5replay saves more than rose for the removed set_speed writes (the likely reason: the model charges them more than
  the posted hardware writes; not measured).

## 8. RTL co-sim result

Lever 13 (feature 83) against lever 0, p1e-3, 2,048 Stim shots, through the Verilator RTL (`MicroBlossomBus.v`, RTL
parity identical, verilator 5.014). Built on the runtime `skip-same` image (the cfg `oncore_skip_same_speed`), commit
346c422 family; the fixed-lever 13 image (`fixed13`) was not co-simulated.

- Lever 0: decodes 2,354, mismatches 0, reads 24,470, writes 48,971, operations 64,553.
- Lever 83: decodes 2,354, mismatches 0, reads 20,093, writes 38,262, operations 49,467.
- Compare (`compare-levers.py`, defects, status and corrections against lever 0): 2,354 identical, 0 differ. Exit 0
  (`CO-SIM LEVER COMPARE PASS`).
- Operations fall by 15,086 (-23%); reads by 4,377; writes by 10,709.

The compare output is rooted as `roots/rtl-cosim-lever83-vs-0-p1e-compare.txt` (with the full build log,
`roots/rtl-cosim-lever83-vs-0-p1e-build.log`). The derivation's output does not hold the lever runs: its install phase
did not copy `cosim-lever*` and `compare.txt` into `$out` (the output holds the lever-0 base only, 306 decodes). The
result above is from the build log. Fixing the install copy in `oncore-lever-cosim.nix` needs a rebuild (about 1.5 h).
