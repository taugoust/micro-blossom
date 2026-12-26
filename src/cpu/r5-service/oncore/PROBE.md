# On-core bench: access probe, readout lever, and their gates

Status: **built and gated offline, not run on rose.** Branch `perf/r5-oncore-access-probe`. Nothing here touched the
board, rose, fpgahog or Vivado. Both features are bench-only (the `ONCORE_AVAILABLE` block of `service.c` and the
`oncore_bench` cfg of the decoder patch); the production build and the default bench run (mode 0, lever 0, no probe)
are unchanged.

## 1. Control block

The bench control block (`oncore_block`, `service.c`) keeps its layout. The three reserved words are now:

| offset | field | host writes | meaning |
|---|---|---|---|
| 52 | `mode` | 0 or 1 | 0 decodes the batch; 1 runs the access probe (anything else refuses) |
| 56 | `variant` | 0..3 | probe only: window attribute (0 the default map, 1 Strongly-ordered, 2 Shareable Device, 3 Normal non-cacheable) |
| 60 | `lever` | 0 or 1 | batch only: 0 the production readout order, 1 the readout lever (section 4) |

The probe block sits after the results (bench + 0x8040, 288 bytes): magic, status, variant, reps, per_rep,
SCTLR before and after, MPUIR data regions, then 16 cases of total, best, ops, reserved.

## 2. The probe

`service.c`, `oncore_probe_run`. Per variant, 16 cases, 8 repetitions of 32 iterations each, timed with the PMU
(PMCCNTR, `mrc p15, 0, c9, c13`). The case list and the window accesses are in `oncore-run.tcl.in`/`oncore_probe.py`:

| case | accesses per iteration | what it shows |
|---|---|---|
| empty loop | 0 | baseline (subtracted) |
| LDR 0x000, LDR 0x008 | 1 each | cost of a 32-bit window load |
| LDRD 0x000, LDRD 0x008 | 1 each | cost of the 64-bit window load (the decoder's readout read) |
| STRH 0 0x018, STR 0 0x018 | 1 each | cost of a store to the clear register (the decoder's plain clear) |
| LDR + LDR, LDRD + LDRD | 2 | whether back-to-back loads pipeline |
| STR + STR | 2 | whether back-to-back stores pipeline |
| STR then LDR | 2 | the store-to-read drain |
| LDR then STR | 2 | read-to-store |
| STR then DSB | 1 | the barrier after a store (the drain, without a read) |
| STR, DSB, LDR | 2 | the drain before a dependent read |
| 4 x STR, 4 x LDR | 4 | sustained store and load rate |

Attribute variants: the probe enables MPU region 11 (8 KiB at `0x80020000`, size field 12, AP full access, the
background map for privileged accesses through SCTLR.BR), with DRACR `0x300` (Strongly-ordered), `0x305` (Shareable
Device), `0x30c` (Normal non-cacheable, shareable), and restores SCTLR and the region after the run. Variant 0 leaves
the MPU as it is (off in the bench). The DRACR/DRSR/SCTLR bit positions follow the ARMv7-R PMSA layout as the
Cortex-R5 uses it; check them against the R5 TRM before a result is quoted (not available offline).

### Safety argument

- **Same accesses as the decoder, same offsets.** Loads: 0x000 and 0x008, the decoder's `verify_hardware` reads
  (32-bit loads of the low words, already read in every preparation). Stores: zero to 0x018, the decoder's clear of
  the accumulated growth, issued after every plain readout (`read_obstacle`, non-KEEP).
- **The clear is a no-op in the probe's state.** The decoder leaves the accumulator at zero after each readout
  (plain: each readout clears it), and the probe runs after the smoke gate, so the accumulated growth is zero. A clear
  of zero then changes nothing.
- **Never touched:** readout words (0x028, 0x030: a read starts a find, `stateReadObstacle`), the instruction (0x010),
  the maximum growth (0x020), and the RW counters of `hardwareInfo` (instruction, readout, transaction and error
  counters, which a write changes). No 64-bit store: the window is 32-bit, so a 64-bit store to 0x018 writes 0x01c as
  well, which the RTL does not map as a register (`otherwise -> hasError`). The probe uses 16- and 32-bit stores only.
- **The probe runs with no decode in flight** (mode 1 is handled only when `go` is set and nothing else runs), and its
  state is `DONE` before any batch. The status word checks the version read at 0x000 before timing; a mismatch stops
  the run (status 2).
- **The MPU variants** change only region 11 for the duration of one run, with SCTLR restored from the value read
  before. The parser fails a variant whose SCTLR does not restore. The MPU never covers the code or data (background
  map for privileged accesses, which is all the bench runs).
- **Failure mode.** A hung access would leave the probe in state RUNNING; the tcl poll then gives up and the stage
  fails (the session stops before any timed batch). The coordinator's reset path applies.

Build check: the probe is in the plain bench firmware (`roots/d9-plain-probe-firmware`). The disassembly contains the
MPU register writes and DSB/ISB of the variant path.

## 3. Static access counts per decode

### R5 (plain, the decoder source and the service-model trace)

The R5 accelerator operations per decode are the 64-bit reads (LDRD) and the 32-bit or 16-bit writes the decoder
issues. Counted from the R5 service-model trace (`microblossom-circuit-level-d9-r5-service-model`, non-offloading
build, the six goldens), reads and writes include the three preparation accesses (verify: 2 reads, reset: 1 write),
which the decoder excludes from `operations`.

| golden | R5 reads (LDRD) | R5 writes | ops (decoder) | readouts |
|---|---|---|---|---|
| empty | 0 | 0 | 0 (no accelerator) | 0 |
| singleton (smoke, other) | 4 | 6 | 10 | 2 |
| direct-pair | 4 | 8 | 12 | 2 |
| four-defect | 10 | 15 | 25 | 5 |
| equal-weight-tie | 6 | 10 | 16 | 3 |

Static sites on the plain path (`src/cpu/r5-service-rust/src/decoder.rs`, `CallbackDriver`):

- **readout** (`read_obstacle`, per find): 2 x `read64` (0x028, then 0x030) and 1 x `write16` clear (0x018).
- **add_defect**: 1 x `write64` (0x010) per defect.
- **find_conflict**: at most 1 x `write16` (0x020), when the cached maximum growth changes (cached per decode).
- **set_speed / set_blossom**: 1 x `write64` (0x010) each.
- **reset** (end of every decode, also the preparation): 1 x `write64` (0x010). The headline span excludes it.
- **verify** (preparation only, after a reset): 2 x `read64` (0x000, 0x008).

So per decode: reads = 2 x readouts; writes = readouts + defects + find_conflict (<= 1) + set_speed + set_blossom + 1.
The singleton's 2 "other" writes are the find_conflict write and one primal update (set_speed or set_blossom); this
split is from the static sites, not a trace.

### A72 (the binding and the decode loop)

| golden | A72 reads (32-bit) | A72 writes | finds |
|---|---|---|---|
| empty | 4 | 3 | 1 |
| singleton | 8 | 7 | 2 |
| direct-pair | 8 | 9 | 2 |
| four-defect | 20 | 19 | 5 |
| equal-weight-tie | 12 | 12 | 3 |

Static sites (`src/cpu/a72/src/binding.rs`, `decode.rs`): `find` = `set_maximum_growth` (1 x `write32`) +
`execute_instruction(FIND)` (1 x `write32`) + `get_single_readout` (4 x `read32` of the obstacle, then 1 x `write32`
clear of the accumulated growth) = **4 reads and 3 writes per find**. `add_defect` = 1 write each; `set_speed` and
`set_blossom` = 1 write each. The reset (`reset_context`, one write and one readout) is outside the timed span. The
measured counts match: each find is 4/3, and the add writes account for the rest.

Comparing like with like: the R5 issues one 64-bit read per 32-bit half of the readout (2 LDRD = 4 read transactions,
the same as the A72's 4 reads per find) and one clear store per readout; the A72 issues the same 4 reads plus two more
writes per find (maximum growth and the explicit FIND instruction). The R5's RTL readout starts the find itself
(`stateReadObstacle` -> `stateReadIssueFindObstacle`), so the R5 has no FIND write and no per-find maximum growth write
when the cached value is unchanged.

Open item: the A72 shows 0 to 1 "other" writes per decode (set_speed / set_blossom), the R5 shows 2 to 5. The
static sites do not say why; it needs a trace on the two decoders, not resolved here.

### Why the R5 solve costs about 226 cycles per op

`solve` (stamp 1 minus stamp 0, singleton) is 2263 cycles for 10 ops, so 226 cycles per op. That average mixes two
things:

- the accesses in the span: 4 LDRD (about 185 cycles each, two AXI transactions of about 92 cycles) and 5 stores
  (about 87 cycles each, the clear and the other writes; the reset is outside the span), about 1175 cycles, about
  117 per op;
- R5 compute in the span: about 1088 cycles, about 109 per op (matching, prime/dual bookkeeping and the readout decode
  in Rust).

The 307 ns per op is the same figure at 737 MHz: 226 cycles per op, averaged. Per access, the R5 load is 251 ns
(185 cycles, two 32-bit transactions) and the R5 store is 118 ns (87 cycles). The A72's read is 140 ns for one 32-bit
transaction, so per transaction the R5 window (about 125 ns) is close to the A72's. The real access gap is the store:
the A72's posted write is 60 ns, the R5's is 118 ns, because the R5 window store is not posted. The probe measures these
(section 2); the 185 and 87 figures come from earlier runs, and the probe rows replace them.

## 4. Readout lever (lever 1)

Lever 0 is the production order: the low readout word (0x028), then the high word (0x030), then the clear.

Lever 1 (`read_obstacle` in the bench patch): read the high word first; read the low word only where the decoder uses
it. The low word is used only by the conflict branch: `conflict_valid != 0 && max_growable == 0`. The other branches
(infinite growth, growth limited by a length, no conflict) return from the high word alone, and their results do not
depend on the low word. Outputs are the same; the operation count falls by one 64-bit read where the low word is unused: the final readout of
each decode in every golden (section 5).

Why the order is valid on the RTL (`src/fpga/microblossom/MicroBlossomBus.scala`, `stateReadObstacle`): the obstacle
read is an unlatched read of the head obstacle, with `obstacleAddress` 0 giving the low word and 8 the high word
(`value4 ## value0` and `value12 ## value8`). Either word can be read first; a read waits for the find only when
`fsmIsLastFindObstacle` is clear. The clear is issued after both reads, as before.

Where the model disagrees: the host software accelerator (`software_accelerator.rs`) serves 0x030 only after 0x028 has
latched the readout. The gate therefore applies `oncore-lever-model.patch` (gate only, not in the production model),
which computes the readout on a high-word read the same way the low-word read does.

Measured on the gate: one LDRD fewer per non-empty decode, the final readout. Projection (singleton, 737 MHz): about
185 cycles (about 8% of the 2263-cycle solve), with the per-access figure from the probe to replace the earlier 185. Lever 2, not prototyped, is to drop the clear store after each readout by keeping the
accumulated growth (the offloading protocol, `KEEP_ACCUMULATED_GROWTH`): one store (about 87 cycles) per readout, so
about 174 cycles per singleton and about 435 per four-defect. Levers 1 and 2 are independent (about 360 cycles per
singleton together).

## 5. Gates

- **Host (offline)**: `oncore-lever-gate.nix` builds the d9 model library with the bench patch (`--cfg oncore_bench`) and
  the gate-only model patch, then runs the six d9 goldens with lever 0 and with lever 1 (`service_test.c` under
  `MICROBLOSSOM_BENCH_HOST_LEVER`: semantic correction checked, correction-edge checksum printed). It fails unless both
  levers pass and the edge checksums are identical.
- **Rose (not run)**: the smoke gate of the bench runs the six goldens through the firmware with both levers
  (`ONCORE_LEVERS=0,1`), and every timed batch is CRC-checked per shot, for both levers.

Result (run offline, `roots/oncore-lever-gate`, `RESULT.txt`: "GATE PASS"):

| golden | ops lever 0 | ops lever 1 | reads lever 0 | reads lever 1 | edges_sum (both levers) |
|---|---|---|---|---|---|
| empty | 0 | 0 | 0 | 0 | 0 (no accelerator) |
| singleton-smoke | 10 | 9 | 6 | 5 | 0 |
| direct-pair | 12 | 11 | 6 | 5 | 1 |
| singleton-other | 10 | 9 | 6 | 5 | 1736 |
| four-defect | 25 | 24 | 12 | 11 | 11936 |
| equal-weight-tie | 16 | 15 | 8 | 7 | 117 |

Both levers pass the six goldens' semantic correction checks, the correction-edge checksums are identical, and the
per-golden trace shape (writes, edge counts, weights) is identical. The only change is one 64-bit read less per
non-empty decode: the final readout, which has no conflict (`max_growable` = 255).

## 6. Firmware and run commands (rose, not run)

Roots (`r5-oncore-bench/roots/`):

- `d9-plain-probe-firmware`: plain bench firmware with the probe and the lever (one image; mode, variant and lever are
  control-block fields). Runtime identity `93232b31…`; platform contract unchanged (`a200ed40…`).
- Offloading: not built. The offloading bench firmware overflows ATCM by 1184 bytes with the probe and lever (ATCM is
  64 KiB; the offloading image had about 192 bytes of headroom before this change). The probe would need about 1.2 KB
  less code there; not attempted.

The session is generated from the mover session (`make_session.py`, same as the bench); it adds the smoke gate over the
levers, the probe stage after the smoke gate, and the batches interleaved per lever. The generated file is
`r5-oncore-bench/session-oncore-probe.sh.new`, with the tools in `r5-oncore-bench/lib-probe/`.

One session, control and lever side by side, with the probe (run after the approval, on rose):

```
cd /home/theo/research/qshell-project/.build/r5-camera-ready && ./rose-queue.sh \
  r5-oncore-bench ARTIFACTS_ENV=/home/theo/research/qshell-project/.build/r5-camera-ready/session-mover/artifacts-d9.mover.env \
  R5_DEBUG=1 R5_DEBUG_HALT=0 R5_FW_OVERRIDE_DIR=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/roots/d9-plain-probe-firmware \
  ONCORE_SET=<SET_DIR> ONCORE_BATCH_SHOTS=1024 ONCORE_SMOKE_SHOTS=6 ONCORE_LEVERS=0,1 ONCORE_PROBE_VARIANTS=0,1,2,3 \
  ./session-oncore-probe.sh.new oncore-plain-probe-d9-1
```

Control only (the batch run, lever 0, no probe), to compare with the earlier plain run:

```
cd /home/theo/research/qshell-project/.build/r5-camera-ready && ./rose-queue.sh \
  r5-oncore-bench ARTIFACTS_ENV=/home/theo/research/qshell-project/.build/r5-camera-ready/session-mover/artifacts-d9.mover.env \
  R5_DEBUG=1 R5_DEBUG_HALT=0 R5_FW_OVERRIDE_DIR=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/roots/d9-plain-probe-firmware \
  ONCORE_SET=<SET_DIR> ONCORE_BATCH_SHOTS=1024 ONCORE_SMOKE_SHOTS=6 ONCORE_LEVERS=0 \
  ./session-oncore-probe.sh.new oncore-plain-probe-d9-ctl-1
```

The session's bind gate may refuse the new runtime identity (`93232b31…`, the old bench's was `b7836daf…`). If the bind
fails on identity rather than on the receipt, add `R5_FW_OVERRIDE_ALLOW_READONLY_DATA=1` as the offloading bench does.
Not verified offline.

Parsers (in `lib-probe/`):

```
python3 -I lib-probe/oncore_probe.py oncore/probe.log oncore/probe.json --mhz 737   # per variant: cycles and ns per access
python3 -I lib-probe/oncore_parse.py oncore/run.log oncore/batches/manifest.json oncore/summary.json --mhz 737
                                                                                  # per lever: phases and ops per decode
```

`oncore_parse.py` reads `batch=` and `lever=` from each `BATCH` line (a line without them is lever 0), requires every
batch for every lever, and prints one block per lever. `oncore_probe.py` checks the status, the state and that SCTLR
restores in each variant.

## 7. Open risks

1. Nothing here has run on hardware. The probe's MPU attribute encodings (DRACR, DRSR, SCTLR.BR) follow the ARMv7-R PMSA
   layout and are unchecked against the Cortex-R5 TRM offline.
2. The lever's HIGH-first read is valid on the RTL by reading (stateless head read), but the model could not show it.
   The rose smoke gate (both levers, six goldens) is the first hardware check.
3. The ATCM headroom of the offloading bench is gone with the probe. Offloading needs a lever-only build or a smaller
   probe.
4. Runtime identity changed (`b7836daf…` to `93232b31…`), which may matter for the bind (see section 6).
5. The A72 and R5 "other" write counts differ (section 3); not resolved.
6. The R5-port question (LPD versus another AXI master path) was not evaluated: the Coyote Versal BD in this checkout
   (`hw/bd/versal/cr_ctrl.tcl`) does not wire the RPU direct window, and the PS (RPU) configuration is not in this
   checkout.
