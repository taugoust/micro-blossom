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

Feature 64 is compiled into its own image. The check in `PrimalNodes::set_speed` costs the other levers about 60 cycles
per shot at p5e-3 (inlined into `temporary_match_with_link`, r5replay), so the skip code is behind the Rust cfg
`oncore_skip_same_speed`, set by the flake definition `circuit-level-d9-oncore-skip-same`
(`microblossom-circuit-level-d9-oncore-skip-same-r5-service-firmware`). The plain image (`circuit-level-d9-oncore`,
`MICROBLOSSOM_ONCORE_NO_SKIP_SAME`) refuses levers 12 and 13 at the batch control, as it refuses lever 3 without the
defer code. The host gate, the co-sim and the skip-same image build with the cfg; lever 10 is the same code in every
image. The offloading on-core image (`circuit-level-d9-offloading-oncore`) is built without the skip code (section 5).

## 5. Gates (merged branch, commit 1a32e50 and its ancestors)

- Host lever gate (`oncore-lever-gate.nix`, six goldens, library with the skip cfg): PASS at levers 0-11 and 12-13
  (correction edges identical to lever 0, trace shapes identical, lever-4 and lever-10 verify runs report no obstacle).
- adv gate (`mover/adv-gate.sh`, `PERSIST=1`, `--rounds 1`, plain image `roots/oncore-plain-nodecheck-acc`): ADV GATES
  PASS, 16 of 16 cases byte-exact (both models, both hosts, pull-read doorbell/300/450/100000).
- Stim replays, 2,048 shots (two batches of `batches-plain`, the per-shot accelerator traces of the merged library at
  lever 10 and lever 13, profile on). The check is the mismatch count:

| image | lever | p1e-3 mismatches | p5e-3 mismatches |
|---|---:|---:|---:|
| plain (`roots/oncore-plain-nodecheck-acc`) | 10 | 0 (0 status failures) | 0 (0 status failures) |
| skip-same (`roots/oncore-skip-same-acc`) | 13 | 0 (0 status failures) | 0 (0 status failures) |

- Offloading on-core image (`circuit-level-d9-offloading-oncore`, no skip code): the host gate with the offloading
  library and the skip cfg passes at levers 0-11 and 12-13 (its verify runs: one check each). The image itself refuses
  levers 8, 16 and 4 (its skip-final and defer code is not built), so lever 10 (19 = 1 + 2 + 16) and lever 13 are
  refused there. Feature 64 alone (lever 12) would apply, but the image has no skip code and no lever 12 measurement.
  Replays on the offloading image, lever 0 (default), 2,048 shots: p1e-3 0 mismatches, p5e-3 0 mismatches.
  The hosted model (`oncore_model.c` on the production offloading model library, 50,000 shots per set) is byte-identical
  to `model-offloading.bin` at p1e-3 and p5e-3.
- RTL co-sim, lever 13 against lever 0 (`oncore-lever-cosim.nix`, p1e-3, 2,048 Stim shots, `levers = [83]`,
  `verifyLevers = []`): see the result line at the end of this section.

## 6. Projection and the measured overhead (r5replay, 2,048 shots, solve p50 in cycles)

r5replay (Unicorn, `replay2048.sh`, the same traces and the same batches for every row):

| build | lever | p5e-3 solve p50 | p5e-3 headline p50 | p1e-3 solve p50 |
|---|---:|---:|---:|---:|
| b2eee1e | 10 | 28,859 | 30,608 | |
| a4ed2e4 (feature 64 check always on) | 10 | 29,826 | 31,573 | |
| a4ed2e4 (feature 64 check always on) | 13 | 28,878 | 30,714 | |
| 99ddb7c | 10 | 27,477 | 29,293 | 4,946 |
| merged, check always on (4691980) | 10 | 27,547 | 29,338 | |
| merged, skip image (`skip-same`) | 13 | 26,652 | 28,461 | 4,939 |
| merged, plain image (1a32e50 plain) | 10 | 27,477 | 29,293 | 4,946 |

- Overhead of the always-on check: +70 solve cycles at p5e-3 on the merged build (`temporary_match_with_link` 1,956 ->
  2,017 cycles per shot; the rest is noise). The plain image is identical to 99ddb7c's lever 10 at both p
  (zero cycles).
- On a4ed2e4 the solve phase's `microblossom_rust_service_decode_window` body grows (16,163 cycles per shot in the
  profile against b2eee1e's unnamed 11,301 + 1,956 + 874 + ...): the check changed the inlining of the decode loop,
  so a4ed2e4 lever 10 is 967 cycles slower than b2eee1e's. The merged build starts from 99ddb7c, which has the
  one-pass defect setup and the no-op `check_node_index`, and does not show this.
- Lever 13 against 99ddb7c lever 10 at p5e-3: -825 solve cycles (-832 headline). Against plain lever 10 on the same
  base: -895 with the check always on.

**Rose disagreement.** On rose the feature-64 saving for a4ed2e4 was about 108 solve cycles (28,368 -> 28,260, 0.16 us
at p50; the parent's measurement of 61xljjvm). r5replay gives -948 for the same build (29,826 -> 28,878). A likely
reason (not measured): the model charges each removed set_speed write more than the rose hardware does. Until a rose
run of the skip-same image, the r5replay saving is an upper bound, not the expected gain.
