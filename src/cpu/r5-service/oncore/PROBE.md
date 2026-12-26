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

Build check: the probe is in the plain bench firmware (`roots/d9-plain-probe-firmware`); the table `oncore_probe_ops`
is in its map and not in the offloading lever-only map.

Handshake (rose failure fix, section 8): the probe writes its token to `probe_back` as its first act, like a batch, and
restores `mode` to batch on every exit. The host waits for the token and a done or refused state, not the state word
alone.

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

Resolved (section 9): the A72 totals include the reset (`decode.rs:44-48`). Counted that way, the A72 and R5 issue
the same set_speed and set_blossom writes (1, 2, 4, 3 for singleton, pair, four-defect and tie).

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

Gate (plain, `roots/oncore-lever-gate`): PASS, both levers, identical edge checksums; operation counts 10 to 9
(singleton-smoke), 12 to 11 (direct-pair), 10 to 9 (singleton-other), 25 to 24 (four-defect), 16 to 15 (equal-weight-tie).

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

## 6. Firmware and run commands (rose)

Roots (`r5-oncore-bench/roots/`):

- `d9-plain-probe-firmware` (store `w5wwiij6…`, firmware-id `657627b8…`, runtime identity `7968d9a3…`): plain bench
  firmware with the probe and the lever (one image; mode, variant and lever are control-block fields). Platform
  contract `a200ed40…` unchanged.
- `d9-offloading-lever-firmware` (store `9v8dp6hc…`, firmware-id `97b025fa…`, runtime identity `dd696b4c…`): offloading
  bench firmware with the lever, no probe.
- Offloading lever-only: `roots/d9-offloading-lever-firmware` (no probe code: `oncoreProbe = false` in the flake, which
  passes `MICROBLOSSOM_ONCORE_NO_PROBE`; the lever is in). Runtime identity `dd696b4c…`. Text 46320 bytes, fits ATCM.
  The probe does not fit the offloading image.

The session is generated from the mover session (`make_session.py`, same as the bench); it adds the smoke gate over the
levers, the probe stage after the smoke gate, and the batches interleaved per lever. The generated file is
`r5-oncore-bench/session-oncore-probe.sh.new`, with the tools in `r5-oncore-bench/lib-probe/`.

Sets (`r5-oncore-bench/sets/`): `golden6-v` (the six goldens, one 6-shot batch) and `golden6x2048-v` (12288 shots, 12
batches). Each has `expected-plain.bin` and `expected-offloading.bin` (the existing golden CRCs for both variants; the
offloading golden run passed with the same table) and the matching `failures-<variant>.json`.

One session, control and lever side by side, with the probe (run after the approval, on rose). The probe stage no longer
gates the batches:

```
cd /home/theo/research/qshell-project/.build/r5-camera-ready && ./rose-queue.sh \
  r5-oncore-bench \
  ARTIFACTS_ENV=/home/theo/research/qshell-project/.build/r5-camera-ready/session-mover/artifacts-d9.mover.env \
  R5_DEBUG=1 R5_DEBUG_HALT=0 R5_FW_OVERRIDE_DIR=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/roots/d9-plain-probe-firmware \
  ONCORE_SET=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/sets/golden6x2048-v ONCORE_VARIANT=plain \
  ONCORE_BATCH_SHOTS=1024 ONCORE_SMOKE_SHOTS=6 ONCORE_LEVERS=0,1 ONCORE_PROBE_VARIANTS=0,1,2,3 \
  ./session-oncore-probe.sh.new oncore-plain-probe-d9-2
```

Short run first (six shots, no probe, both levers) to check the handshake and the lever path:

```
cd /home/theo/research/qshell-project/.build/r5-camera-ready && ./rose-queue.sh \
  r5-oncore-bench \
  ARTIFACTS_ENV=/home/theo/research/qshell-project/.build/r5-camera-ready/session-mover/artifacts-d9.mover.env \
  R5_DEBUG=1 R5_DEBUG_HALT=0 R5_FW_OVERRIDE_DIR=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/roots/d9-plain-probe-firmware \
  ONCORE_SET=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/sets/golden6-v ONCORE_VARIANT=plain \
  ONCORE_SMOKE_SHOTS=6 ONCORE_LEVERS=0,1 \
  ./session-oncore-probe.sh.new oncore-plain-golden6-lever-1
```

The offloading lever build uses the same commands with `R5_FW_OVERRIDE_DIR=…/roots/d9-offloading-lever-firmware`,
`ONCORE_VARIANT=offloading` and `ONCORE_PROBE_VARIANTS` unset (no probe in that image).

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

Parsers and tools (`lib-probe/` in the run package; sources `probe-lib/` in this directory):

```
python3 -I lib-probe/oncore_probe.py oncore/probe.log oncore/probe.json --mhz 737   # per variant: cycles and ns per access
python3 -I lib-probe/oncore_parse.py oncore/run.log oncore/batches/manifest.json oncore/summary.json --mhz 737
                                                                                  # per lever: phases and ops per decode
```

`oncore_parse.py` reads `batch=` and `lever=` from each `BATCH` line (a line without them is lever 0), requires every
batch for every lever, and prints one block per lever. `oncore_probe.py` checks the status, the state and that SCTLR
restores in each variant.

## 7. Open risks

1. Nothing here has run on hardware since the rose failure in section 8. The probe's MPU attribute encodings (DRACR, DRSR, SCTLR.BR) follow the ARMv7-R PMSA
   layout and are unchecked against the Cortex-R5 TRM offline.
2. The lever's HIGH-first read is valid on the RTL by reading (stateless head read), but the model could not show it.
   The rose smoke gate (both levers, six goldens) is the first hardware check.
3. The ATCM headroom of the offloading bench is gone with the probe. Offloading needs a lever-only build or a smaller
   probe.
4. Runtime identity changed (`b7836daf…` to `93232b31…`), which may matter for the bind (see section 6).
5. The set_speed premise did not hold (section 9): the A72 and R5 issue the same set_speed and set_blossom writes.
6. The R5-port question (LPD versus another AXI master path) was not evaluated: the Coyote Versal BD in this checkout
   (`hw/bd/versal/cr_ctrl.tcl`) does not wire the RPU direct window, and the PS (RPU) configuration is not in this
   checkout.

## 8. Rose failure of `oncore-plain-probe-d9-1` (root cause and fix)

Result on rose: bind and smoke passed (six goldens byte-exact), then `PROBE variant=0 state=2 status=15
mpu_regions=15 sctlr_before=15 sctlr_after=4294967295`, words alternating 0xffffffff and 15. No variant beyond 0 and no
batch ran (the probe stage set `ONC_GATE=0`). Unbind returned result 4, `healthy=0`, `binding_state=3`.

Root cause (the host side, shown offline with a stub core that starts a run after K state reads):

- After the smoke gate the state word is 2 (DONE). The probe stage wrote `mode=1`, `variant`, `go=1` and polled the state
  word, which still read 2: the poll returned at once and the stage read the probe block before the core had taken `go`.
  The block then held its power-up content (0xffffffff/0xf), which is the rose pattern. The old run script is
  reproduced here as a stale-state failure: `PROBE variant=0 state=2 status=4294967295 …`.
- It then wrote `mode=0`, at once. A core that had not taken `go` yet dispatches a batch, not a probe, so the probe may
  never have run (the rose log cannot say which).
- The batch loop has the same hazard: after `go=1` the state word of the previous batch reads done. The parser's
  probe-word check was the only guard against it.
- The session then set `ONC_GATE=0` and skipped the lever batches, and went on to teardown while the core still had
  `go` set. The unbind failure (result 4, `healthy=0`) is consistent with that, but the rose logs do not prove it; the
  next run's unbind receipt and the state words will.

Fix:

- Host (`probe-lib/oncore-run.tcl.in`): every run waits for idle (`go` 0 and state 0, 2 or 3) before it writes, and
  waits after `go=1` for the core's echo of its token in `probe_back` and for done or refused. The probe token is
  `0x50000000 + variant`; the batch token is unchanged. `mode` goes back to 0 only after the echo.
- Firmware (`service.c`, probe path only): the probe writes `probe_back = probe` first, and restores `mode` to batch on
  every exit (including the refusal). The batch path is unchanged.
- Session (`make_probe_session.py`, derived from the bench session): the probe stage records ONCORE_PROBE PASS or FAIL
  and does not set `ONC_GATE`; the lever batches run after it. ONC_LIB is `probe-lib`.
- Offline check: the stub core reproduces the stale read with the old script and reads the probe block with the new one
  (`/tmp/oncore-probe-work/race`, not committed). The end-to-end host flow (pack with `--variant`, smoke, probe, 24
  batch lines for 12 batches and two levers) runs through both parsers; the stub's numbers are not measurements.

Not verified offline: the rose result of the fixed session, and whether the teardown cause above is the whole story for
`healthy=0`. Check the next unbind receipt.

## 9. set_speed writes: the premise does not hold

The request: the R5 does 2-5 set_speed writes per decode where the A72 does 0-1. Checked against the code and the trace.

- Both decoders run the same primal code (`blossom-nostd/src/primal_module_embedded.rs`, `primal_nodes.rs`
  `set_speed`), and both drive the accelerator through `DualModuleStackless<DualDriverTracked<driver>>`. The A72's
  `DualDriver` writes one instruction per `set_speed` (`embedded/src/dual_driver.rs:23-24`). So the set_speed count is
  the same for the same obstacle sequence.
- The A72 numbers I used earlier left out the reset. `decode.rs:44-48` (`PhaseCounts::total`) includes `reset`, and
  each per-case count in the README is that total. Counted with the reset, the A72 writes are: adds (one per defect),
  per find 2 (set_maximum_growth, then the clear in `get_single_readout`, `binding.rs:205`), set_speed and
  set_blossom, and one reset. Subtracting the adds, finds and reset leaves the set_speed/set_blossom writes: singleton 1,
  pair 2, four-defect 4, equal-weight-tie 3.
- The R5 host trace (`roots/oncore-lever-gate/mmio-trace-lever0.log`, lever 0) gives the same set. The singleton decode:

  ```
  0 R 0x000  verify (prep)         1 R 0x008  verify (prep)        2 W 0x010=0x24  reset (prep)
  3 W 0x010=0x2   add_defect       4 W 0x020=0x7fff  find_conflict: max growth (cached per decode)
  5 R 0x028  readout 1 low         6 R 0x030  readout 1 high        7 W 0x018=0  clear (readout 1)
  8 W 0x010=0x0   set_speed/set_blossom (the only one)
  9 R 0x028  readout 2 low        10 R 0x030  readout 2 high (no conflict)   11 W 0x018=0  clear (readout 2)
  12 W 0x010=0x24 reset
  ```

  Decode writes: 6 (3, 4, 7, 8, 11, 12). Their breakdown: add 1, clear 2, max growth 1, set_speed 1, reset 1. The A72's
  singleton writes are add 1, max growth 2 (one per find), clear 2, set_speed 1, reset 1 (total 7, README).

One-to-one, per find (solve phase):

| | A72 (`dual_driver_tracked.rs:52-64`, `dual_driver.rs:38`, `binding.rs:198-209`) | R5 (`decoder.rs` `CallbackDriver`) |
|---|---|---|
| reads | 4 x 32-bit (the obstacle words) | 2 x 64-bit (0x028, 0x030): the same four 32-bit transactions |
| max growth write (0x020) | 1 per find (no cache) | 1 per decode (cache `maximum_growth`, cleared by reset) |
| FIND instruction | none (the readout starts the find in the RTL) | none |
| clear write (0x018) | 1 | 1 |

So the R5 does one write per find (the clear) where the A72 does two (max growth and clear). No set_speed write is R5-only,
and nothing the A72 does is missing from the R5 except its per-find max growth, which the R5 already does once per decode.
The rule (drop work the A72 does not do) therefore gives no set_speed lever. A set_speed that writes an unchanged speed
would be a cost both decoders pay; dropping it would be a semantic change for both, not an R5 cost, and it is not built.

## 10. Lever 2 (drop the per-readout clear): not built

The rule: drop the clear store only if the A72 does without it. It does not: `binding.rs:205-206`,
`get_single_readout`, writes the clear after every readout ("clear the accumulated grown value after consuming it").
So lever 2 is not built, and the co-sim, Stim sample and regenerated golden it would need are not run. r5replay is not
used for the bench (section 5 of the bench README: its provider model has gaps).

## 11. Offloading lever-only build

`roots/d9-offloading-lever-firmware` (no probe, lever 0 and lever 1) fits ATCM: the readout is read through one
out-of-line helper, which keeps the code small. Two earlier forms overflowed by 536 and 104 bytes; the helper form is
the one built. The offloading model gate (`--arg offloading true`) passes: `roots/oncore-lever-gate-offloading`, "GATE PASS", lever 1
removes one 64-bit read per non-empty decode (singleton 5 to 4 operations, direct-pair 6 to 5, four-defect 8 to 7,
equal-weight-tie 13 to 12; empty 0), with identical edge checksums.

Projected cycles per golden (lever 1 against lever 0, 737 MHz): one LDRD fewer per non-empty decode, about 185 cycles
(251 ns) for each of singleton-smoke, singleton-other, direct-pair, four-defect and equal-weight-tie, 0 for empty. The
185 is the earlier LDRD figure; the probe's LDRD row replaces it.
