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

## 4. Lever 12 and lever 13

| id | feature | meaning |
|---|---:|---|
| 11 | 32 | reserved (the decode worker's `check_node_index`); `ONCORE_LEVER_RESERVED` in the table |
| 12 | 64 | feature 64 alone: do not write a set_speed whose speed the node already has |
| 13 | 83 | lever 10 (19 = 1 + 2 + 16) with feature 64: the candidate default for the on-core bench |

The default lever is still 10 (`MICROBLOSSOM_ONCORE_DEFAULT_LEVER`); select 13 through the batch control's lever word
(the session's `ONCORE_LEVERS=13`).

## 5. Gates

- Host lever gate (`oncore-lever-gate.nix`, six goldens): PASS at levers 0-10 and 12-13 (the output at each lever
  equals lever 0's correction edges).
- Software trace, 2,048 shots per set: lever 13 gives the same status, count and correction edges as lever 10 on
  every shot (both sets).
- Firmware replays (`replay_shots`, two 1,024-shot batches per set, the firmware's own accelerator stream checked
  against the trace): 0 mismatches, 0 status failures, for the lever-10 default firmware and the lever-13 default
  firmware, at both p. The lever-10 default firmware also runs lever 13 when the batch selects it (the host lever word).
- adv gate (`adv-gate-trace.sh`, PERSIST=1, the request path on the six goldens, lever 0 trace, with the
  preparation prefix kept only on the first non-empty case, as `replay_shots` does): PASS on both the lever-10
  deliverable firmware and the lever-13 default test firmware. The unstripped trace failed on the preparation
  prefix (a trace-format mismatch, not a firmware fault); the stripped trace is the one that passed. The request path always runs the production
  access order (it does not read the batch lever), so this gate covers the request path, not lever 13.
- RTL co-sim (`oncore-lever-cosim.nix`, p1e-3, levers 0, 64 and 83, 2,354 decodes each: the 2,048-shot set plus
  the corpus and random cases): every run has `mismatches=0`, `violations=0` and `RTL_PARITY identical`
  (`MICROBLOSSOM_BENCH_COSIM lever=0|64|83`). The derivation still fails at the `compare-levers` step: that step read
  the 306-decode base run as lever 0 instead of the 2,354-decode lever-0 run (the known mis-comparison). So the
  per-syndrome equality of levers 64 and 83 to lever 0 on RTL is NOT verified by the derivation; the software model
  equality (section 5, trace check) and the firmware replays cover the same decodes at the replay level.

## 6. Projection (r5prof model, cycles at 737 MHz)

| set | lever 10 headline p50 / mean | lever 13 headline p50 / mean | delta |
|---|---:|---:|---:|
| p5e-3 | 31,573 / 33,582 | 30,714 / 32,530 | -859 / -1,052 cycles (solve p50 -948) |
| p1e-3 | 5,802 / 6,034 | 5,805 / 5,989 | +3 / -45 cycles |

Projected on the rose figures (7.31 and 40.08 µs p1e and p5e, plain headline): p5e-3 about 38.7-38.9 µs (-1.2 to -1.4 µs, the p50 and mean deltas);
p1e-3 about 7.31 µs (flat). These are model deltas applied to the rose baseline, not a rose run.
