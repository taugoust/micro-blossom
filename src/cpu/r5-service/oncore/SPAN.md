# On-core decode span: the A72 bench and the R5 bench

## A72 reference (the d9 numbers)

The d9 A72 numbers (REPORT.md §8, `d9-rose-1`) come from micro-blossom
`feature/a72-circuit-d9-direct-posted` at 4a49fb0. Its bench is `src/cpu/a72/src/decode.rs` (the
mainline copy at a7db502 has no offloading completion; the 4a49fb0 copy is the one that ran).
Counter: CNTVCT_EL0 at 100 MHz (10 ns tick). `decode_ticks` is the headline ("decode");
`total_ticks` adds the reset ("+reset").

Timed span (4a49fb0, `src/cpu/a72/src/decode.rs`):

| item | where | inside the headline span? |
|---|---|---|
| start timestamp | `start_time = timestamp()` at line 169 (before the add_defect loop) | start |
| defect load: `add_defect` per defect (MMIO writes) | lines 170-174 | inside |
| obstacle solve: `find_obstacle` / `resolve` loop, max-growth write inside find_obstacle | lines 177-184; max-growth write `set_maximum_growth` at `src/cpu/embedded/src/dual_driver.rs:38-39`, called from `src/cpu/blossom-nostd/src/dual_driver_tracked.rs:64` | inside |
| matching readout: `iterate_perfect_matching` and the string formatting | lines 190-215 | inside |
| offloading pre-match completion (`graph.complete`), only if `offloading` and defects are missing | lines 217-243 (`complete_ticks` at 227) | inside (zero on the d9 run: `offloading=0`) |
| end of headline: `decoded_time = timestamp()` | line 245 | stop |
| primal and dual reset (accelerator RESET instruction) | lines 247-248 | outside headline, inside "+reset" |
| write drain: `binding::drain_writes()` | line 251 (`src/cpu/a72/src/binding.rs:61` in 4a49fb0) | outside headline, inside "+reset" |
| end timestamp for "+reset" | line 252 | stop of "+reset" |
| correction materialization | none. The A72 never builds a correction: it reads out the matching | not in A72 at all |
| result compare | `first_pass_matchings` / `repeat_mismatches` at lines 256-258, after `decoded_time` | outside |
| reset_all and hardware-info check | line 120 (`reset_all`), line 103 (`checked_hardware_info`) | outside (before the loop) |
| graph or config load | none on the A72 for the circuit graph: the accelerator holds the graph; `DirectEdges` is only for offloading (`--graph`) | outside |
| accelerator reset per decode | `primal.reset(); dual.reset()` at 247-248 | outside (after the timer) |

The MMIO access counters (`binding::access_counts()`) are read around each phase on the A72; they are
bookkeeping and are not part of the timer's work.

A72 hardware check (4a49fb0 `binding.rs:291-293`, `check_hardware`):
`IS_64_BUS` is rejected. The d9 run reported `offloading=0` and a 32-bit bus image. The R5 mover image
reports flags 0x2B, which has IS_64_BUS (bit 5) and SUPPORT_OFFLOADING (bit 1): see
`src/cpu/r5-service-rust/src/decoder.rs:36-42`. The A72 binary therefore refuses this accelerator.

## R5 span (a7db502 decode path, `src/cpu/r5-service-rust/src/decoder.rs` and `src/cpu/r5-service/service.c`)

Line numbers of `decoder.rs` are of the bench archive's file: the production file with
`src/cpu/r5-service-rust/oncore-bench.patch` applied (the stamps are not in the production source).

The bench calls the same entry as `decode_request` (`service.c:969`,
`microblossom_rust_service_decode_window`, RPU direct window) with the defects already in the record.

C side (`src/cpu/r5-service/service.c`):

| item | where | in span? |
|---|---|---|
| request packet checks (length, header, graph identity, defect order and range) | `decode_request` lines 897-905 | not measured by the bench (the shot record is parsed by the bench; the A72 does no such checks) |
| `zero_request_range` | line 932 | not measured |
| `rust_service_contract_matches()` | line 952 | not measured (A72: none) |
| `count == 0` early return (no Rust call, no accelerator access) | lines 956-961 | production only; the bench calls the decoder for every shot, empty ones included (see "Empty shots") |
| start: `start = service_cycles()` | `src/cpu/r5-service/service.c` `oncore_run`, before the call | start of the outer timer (`total`) |
| Rust call `microblossom_rust_service_decode_window` (window base RPU_ACCELERATOR_BASE) | service.c `oncore_run` (`microblossom_rust_service_decode_window(RPU_ACCELERATOR_BASE, ...)`) | inside |
| stop: `end = service_cycles()` after the call | service.c `oncore_run` | stop of `total` |
| correction CRC check, correction clear | service.c `oncore_run`, after `end` | outside |

Rust side (`src/cpu/r5-service-rust/src/decoder.rs`, stamps added for feature `bench`):

| phase stamp | place | meaning |
|---|---|---|
| stamp 0 | `decoder.rs:771` (before the add_defect loop, after the prepared branch at 745-770) | headline start (A72 `start_time`) |
| stamp 1 | `decoder.rs:827` (after the obstacle loop, before the matching readout) | end of load+solve |
| stamp 2 | `decoder.rs:870` (after the matching readout and its validity check) | end of matching readout |
| stamp 3 | `decoder.rs:894` (after `prematch::complete` and `record_prematched`, offloading builds) | end of pre-match completion |
| stamp 4 | `decoder.rs:908` (after `materialize_validated_correction`) | end of materialization |
| stamp 5 | `decoder.rs:922` (after `primal.reset`, accumulated-growth clear and `dual.reset`) | end of reset |

Work before stamp 0 (R5 extra, reported as `pre`): decoder entry, `defects` parse and validation
(`decoder.rs:720-733`), `driver.begin`, `primal.reset()` (line 742), the accelerator verify (only on the
first decode after a reset: `prepared` is kept across window decodes), and `blossom_tracker.clear()`.

## The headline (A72-matching) span on the R5

`headline = stamp 3 - stamp 0` = load + solve + matching readout + pre-match completion.
Pre-match completion is inside the headline because the A72 (4a49fb0) times `graph.complete` inside
its decode on an offloading accelerator. On the d9 mover image it always runs in the R5 decode.

Reported separately, both ways:

- `matching_only = stamp 2 - stamp 0` (no pre-match completion; not a valid decode on the offloading image)
- `+materialize = stamp 4 - stamp 0` (A72 has no correction materialization)
- `+reset = stamp 5 - stamp 0` (A72 "+reset" analogue: primal and dual reset)
- `pre`, `total` (outer call, incl. the Rust entry and the defect parse)

## Empty shots

The R5 decoder returns for an empty syndrome before the accelerator (`decoder.rs:734-736`): no
operations, no stamps 1-5 (they stay 0, so the phases read 0). The A72 runs one find_obstacle with no
defects (1 MMIO read, 2 writes, see `a72-d9/sets/r5d9/decode.a72.log`: `A72_CASE index=0 ... obstacles=1`).
The R5 empty row is therefore not comparable and is reported as such.
