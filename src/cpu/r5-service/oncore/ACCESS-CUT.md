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
| 14 | 211 | lever 13 for decodes of at least 13 defects (19 + 64 + 128), lever 10 below: section 9 |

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
- adv gate (`mover/adv-gate.sh`, `PERSIST=1`): the plain runtime image passed 16 of 16 with the lever-0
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

## 9. Defect-count threshold of feature 64 (lever 14, not adopted)

Lever 14 (feature bits 211 = 19 + 64 + 128; fixed build `circuit-level-d9-oncore-lever14`, mask 211) applies feature 64
only to a decode of at least 13 defects (feature 128); a smaller decode is lever 10's access stream.

K from the rose per-shot data (session-mover `oncore-plain-stim-{p1e3,p5e3}-{fxl-4,acf-1}`: lever 10 and lever 13, the
same 50,000 shots of each Stim set; headline = solve + readout + prematch, lever 13 minus lever 10, cycles):

| defects | p1e-3 shots | p1e-3 mean | p5e-3 shots | p5e-3 mean |
|---:|---:|---:|---:|---:|
| 11 | 877 | +5.1 (se 3.5) | 214 | +0.4 (se 7.2) |
| 12 | 1,157 | +17.1 (se 2.8) | 352 | -6.5 (se 6.0) |
| 13 | 351 | -8.6 (se 6.3) | 443 | -21.2 (se 6.4) |
| 14 | 394 | +7.7 (se 6.2) | 705 | -15.5 (se 4.8) |
| 15 | 130 | -31.0 (se 12.4) | 817 | -46.6 (se 5.4) |

Sum over the shots at or above K, per shot of the set (p1e-3 / p5e-3): K 12: +0.14 / -259.3; K 13: -0.26 / -259.3; K 14:
-0.20 / -259.1. K = 13 is the lowest K at which the lever-13 mean is negative at both p, and the p1e-3 sum is at its
minimum for K 10 to 16. The r5replay model (2,048 shots) puts the crossover lower (5 at p1e-3, 11 at p5e-3); the rose
data are the guide (the model overstates the gain).

Implementation (commits 532ae9a to 90d2f3c; 90d2f3c is the form measured below; ece4af8 does not link, its ATCM is
148 bytes over):
- `oncore-bench.patch`: `skip_same_speed(lever, defect_count)` = feature 64 and (no feature 128 or defect count >= 13);
  the decode body is generic over that flag (`decode_body::<SKIP>`), `decode_with_workspace` picks the instance with one
  branch on the defect count; the skipping instance resolves through `SkipSameSpeed`, a DualInterface wrapper.
- `oncore-bench-primal.patch`: `DualInterface::skips_same_speed` (default false), read by `PrimalNodes::set_speed`
  (replaces the `BENCH_SKIP_SAME_SPEED` static; the runtime check of 532ae9a costs about 60 cycles at p1e-3).
- `service.c`: lever id 14 = 211 (refused by images without feature 64); `oncore-lever-gate.nix`: lever 14 and fixed 14.

Gates (commit 90d2f3c):

| gate | result |
|---|---|
| `oncore-lever-gate` (six goldens; levers 0-14; fixed 10, 13, 14 libraries) | PASS |
| adv-gate, PERSIST=1, fixed-14 request trace (`d9-bind-fin14-stripped.txt`), OPS_ONLY=1 | ADV GATES PASS, 16 of 16 ops-only |
| 2,048-shot replays, ONCORE_LEVER=14, p1e-3 and p5e-3 | 0 mismatches, 0 status failures |
| per-access trace split, all 50,000 shots of each set (`cmp_traces.py`) | PASS: shots below 13 defects (48,915 at p1e-3, 880 at p5e-3) equal lever 10's access trace; shots at or above 13 equal lever 13's (1,085 and 49,120) |
| r5replay headline p50, p1e-3: lever 14 5,333 vs lever 10 5,161 (fixed 10 replay) | FAIL: +172 (the gate is within 5) |
| r5replay headline p50, p5e-3: lever 14 28,202 vs lever 13 27,323 (fixed 13 replay) | FAIL: +879 (the gate is at or below lever 13) |

Why the performance gates fail (measured, r5replay, 2,048 shots):
- The split itself costs the plain path: lever 10 built from the same code (no skip instance, the decode generic) is
  5,176 at p1e-3, +15 over 5,161.
- With the skipping instance in the same function, the plain path costs about +200 at p1e-3 (the solve loop not
  inlined; `obstacle_is_safe` not inlined, +110 cycles per shot). Forced inlining brought it to +172. Making the whole
  decode body generic overflows ATCM by 148 bytes.
- The skipping instance does not keep lever 13's speed at p5e-3: its solve is 26,373 cycles against 25,483 for lever 13
  and 26,364 for lever 10 (its primal calls are not inlined as in the lever-13 build).
- The runtime variant (static flag in `set_speed`, first commit 532ae9a): 5,221 at p1e-3, 27,609 at p5e-3.

Projection. Rose per-shot data (not the model): a threshold at 13 gives p1e-3 p50 4,932 (= lever 10), mean -0.3 cycles;
p5e-3 p50 27,005 (= lever 13), mean -259 cycles (-0.35 us at 737 MHz). Choosing lever 10 for p1e-3 and lever 13 for
p5e-3 (one fixed firmware per p, no split) gives the same figures without any code change. A single firmware with the
split gives no gain beyond that. Not adopted; the firmware is rooted as `roots/fixed-hybrid-K13` (ONCORE_LEVERS=14) and
was not copied to rose, because its performance gates fail.
