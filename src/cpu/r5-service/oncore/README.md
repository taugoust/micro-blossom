# R5 on-core decode bench (d9): run package

Status: the golden smokes passed on rose (`session-mover/runs/oncore-plain-d9-golden-1`, 12,288 shots byte-exact;
`oncore-off-d9-golden-1`, the same). The Stim sets are converted and their expected outputs are computed with the
hosted models (§4). Not yet run on rose: the Stim batches. Headline: **plain** R5 (non-offloading direct window) on
the plain d9 mover image (`session-mover/artifacts-d9.mover.env`, app `a71gbfd3`), against the **A72 d9
non-offloading** image. Secondary: R5 offloading (`artifacts-d9.mover-off.env`, app `0m0gmsac`) against a new A72 d9
offloading image (being prepared by another worker).

Branch `perf/r5-oncore-bench` (worktree `/home/theo/.worktrees/microblossom/perf-r5-oncore-bench`), base a7db502.
Span document: `src/cpu/r5-service/oncore/SPAN.md`. This README is also `src/cpu/r5-service/oncore/README.md`.

## 1. Span

Full file:line table in `SPAN.md`.

- **A72** (REPORT §8 d9 rose; 32-bit bus, offloading=0): micro-blossom 4a49fb0 `src/cpu/a72/src/decode.rs`. Headline =
  first `add_defect` (169) to the matching readout (decoded_time, 245). Offloading `graph.complete` (217-243) is inside
  it on an offloading accelerator. "+reset" (247-252). Outside: correction materialization (never on the A72), result
  compare (256-258), reset_all (120), hardware check (103).
- **R5 headline** = `stamp 3 - stamp 0` in `decoder.rs` (bench archive): stamp 0 before the add_defect loop (771),
  stamp 3 after the readout and `prematch::complete` (894). On the plain image `prematch` is not compiled in (offloading
  feature only), so the plain headline is load + solve + readout, the A72's work.
- **Reported separately:** matching only (stamp 2 - 0); +materialize (stamp 4 - 0; the A72 has none); +reset (stamp
  5 - 0); pre (decoder entry, defect parse, driver begin, primal reset). The C-side request checks of `decode_request`
  (service.c 897-905, 932, 952) are outside the span and not measured.
- **Empty shots:** the R5 returns before the accelerator (decoder.rs 734-736); the A72 does one `find_obstacle`. Empty
  shots are reported in their own column (§5), and `pre` is set to 0 for them (§5.3).

## 2. Firmware (both variants built; unchanged this round)

| variant | flake attribute | roots | runtime identity | ABI | `.text` / `.bss` |
|---|---|---|---|---|---|
| **plain (headline)** | `microblossom-circuit-level-d9-oncore-r5-service-firmware` | `roots/d9-plain-oncore-firmware` (`/nix/store/cr4ba56w…`) | `b7836daf…` | `microblossom-circuit-level-d9-coprocessor-v1` | 0x9fa8 / 0xb880 |
| offloading (secondary) | `microblossom-circuit-level-d9-offloading-oncore-r5-service-firmware` | `roots/d9-oncore-firmware` (`/nix/store/9br7xrrh…`) | `45c05634…` | `microblossom-circuit-level-d9-offloading-coprocessor-v1` | 0xb630 / 0xc344 |

- Both: contract `a200ed40…`; `.correction_table` at 0xfffc0000 (85,934 B), unchanged. Golden smokes ran on
  `cr4ba56w` (plain) and `9br7xrrh` (offloading), the same two builds as the roots.
- Plain: `circuit-level-d9-oncore` = production `circuit-level-d9` + `oncoreBench`. Offloading:
  `circuit-level-d9-offloading-oncore`. The bench is the `--cfg oncore_bench` decoder patch
  (`src/cpu/r5-service-rust/oncore-bench.patch`) and `MICROBLOSSOM_ONCORE_BENCH`. Production definitions unchanged; the
  production offloading firmware builds with its pinned archive (`roots/d9-offloading-production-firmware-check`).
- Images: the plain mover image's bound identity is `7c64fe4b…` (contract `a200ed40…`), no read-only relaxation needed.
  The offloading mover image expects `cb7877c9…` / `4d7eb041…`; the offloading bench loads with
  `R5_FW_OVERRIDE_ALLOW_READONLY_DATA=1`.
- **The firmware of this round is the same as the golden-smoked build.** Only the parser changed (§5).

## 3. Accelerator flags word, the A72 check, and the bus width

- **Plain image: flags `0x0029`** (bit 0 add-defect vertex, bit 3 hard-coded weights, bit 5 64-bit bus). Evidence: the
  plain firmware's `HARDWARE_FLAGS` is `0x29` (`decoder.rs:36-42`, verify requires equality), and the plain mover run
  `session-mover/runs/mover-d9-stack-2` passed `BIND` and six byte-exact decodes on the image. The raw word is not in the
  receipts. Bit map: `src/fpga/microblossom/MicroBlossomBus.scala:136-140`.
- **Offloading image: `0x002B`** (adds bit 1). **A72 d9 image: `0x0009`** (`A72_HARDWARE info=240123c0,00000001,04040a01,00090009`):
  bits 0 and 3, no 64-bit bus, `offloading=0`.
- **Would the A72 binary refuse the plain image? Yes.** `checked_hardware_info` runs first (`decode.rs:103`) and
  `check_hardware` rejects `IS_64_BUS`. The headline is the same span, the same non-offloading design and the same graph,
  but not the same bus width. The access counts (§6) show that effect.

## 4. Stim sets and expected outputs

Sets: `sets/stim-p1e-3/` and `sets/stim-p5e-3/` (50,000 shots each; graph sha `9582b1c0…`, 433 vertices, 1737 edges,
capacity 360, max defects 25 and 53, 0 over capacity). Source: `r5-stim-bench/sets/{p1e-3,p5e-3}/` (the worker's final
sets; seed 20261226).

Per set:

| file | content |
|---|---|
| `shots.bin` | default format, 50,000 shots (copy of the worker's) |
| `expected-plain.bin`, `expected-offloading.bin` | u32 count, then CRC32 per shot over `u16 correction count, edges (u16 LE)` (our convention, the firmware's). A shot with a non-OK status has the CRC of an empty correction (what the firmware computes after a failed decode). |
| `failures-plain.json`, `failures-offloading.json` | the shots with an expected status (shot index, status) |
| `crosscheck-plain.json`, `crosscheck-offloading.json` | the model's status histogram and the cross-check against the worker's table |
| `batches-plain/`, `batches-offloading/` | 49 batches of 1024 shots (last: 848), each `batch-NNNN.bin` + `manifest.json` (per batch: `expected_failures`, `expected_statuses`, `empty_shots`) |
| `smoke-plain/`, `smoke-offloading/` | the first 6 shots as one batch (the smoke gate) |
| `cases.defects`, `expected.txt`, `graph.json`, `manifest.json` | the worker's A72-format files (the A72 uses `cases.defects`) |

Expected outputs come from the hosted models (`src/cpu/r5-service/oncore/oncore_model.c`), built against the
`r5-rust-service-model-library` of each variant (`nix build` of the library derivations; `roots/d9-plain-service-model-lib`,
`roots/d9-offloading-service-model-lib`). The model is the software-accelerator path the service model uses.

**Results**

| set | variant | shots | status 0 | expected status | empty shots |
|---|---|---|---|---|---|
| p1e-3 | plain | 50,000 | 50,000 | none | 2,746 |
| p1e-3 | offloading | 50,000 | 50,000 | none | 2,746 |
| p5e-3 | plain | 50,000 | 50,000 | none | 0 |
| p5e-3 | offloading | 50,000 | 49,999 | **shot 11233 (status 4, ACCELERATOR_INCOMPLETE; 40 defects)** | 0 |

- Node-space cap: no shot is refused for it (max 53 defects; the bench cap is 360).
- The status-4 shot is in the batches (`batch 10`, local index 993), is expected as status 4 and is counted as a refused
  decode, not as a mismatch (§5.2). The plain model decodes it with status 0. Shot 11233 is the only status-4 shot the
  offloading model reports, which matches the worker's `expected-summary.json`.

**Cross-checks**

1. Six goldens: the model's edges equal the golden `edges` lists exactly, for both variants (`sets/golden6`).
2. Model weight vs `expected.txt`: the correction weight of the model (sum of graph edge weights) equals the reference
   `correction_weight` on the first 300 shots of p1e-3, both variants (300/300).
3. First 2,048 shots of each set, both variants: the model run with a fresh accelerator per shot (as the trace tool does)
   is identical to the shared-accelerator run used for the full set (`model/<p>/fresh2048-*.bin` vs `reuse2048-*.bin`).
   This checks the model's accelerator reuse. It does not check the firmware on those shots: that needs a rose run.
4. **The Stim worker's `expected.bin` (delivered, `r5-stim-bench/README.md` §3, commit 60dec6b)**: 8-byte records per shot,
   `u32` correction weight (fusion minimum) and `u32` CRC32 of the payload (u16 edge count, then edges); marker
   `0xffffffff` for status 4. Our CRC convention is the same. `oncore_pack.py model --worker-expected` reads it as records
   and compares every shot:

   | set | variant | CRC equal | marker shots | differing shots | weight differs from the fusion minimum |
   |---|---|---|---|---|---|
   | p1e-3 | offloading | 50,000 | 0 | 0 | 0 |
   | p1e-3 | plain | 49,998 | 0 | 2 (tie corrections) | 0 |
   | p5e-3 | offloading | 49,999 | 1 (shot 11233) | 0 | 0 |
   | p5e-3 | plain | 49,801 | 1 (shot 11233; the plain decodes it) | 199 (tie corrections) | 0 |

   The worker's table is the offloading reference, so it matches our offloading expected output exactly. Plain and offloading
   can choose different minimum-weight corrections on ties; for every shot both corrections have the fusion-blossom minimum
   weight. Each variant's expected output is its own model output (the plain file is not the offloading one).

   *Correction of an earlier note:* I had reported the worker's table as misaligned. That came from reading the file as a flat
   `u32` array, not as the records the worker specifies. The table is not misaligned.

**Refused shot 11233 (p5e-3)** (`r5-stim-bench/README.md` §4, confirmed here)

- Offloading: status 4 (ACCELERATOR_INCOMPLETE) in the hosted model, 40 defects; `failures-offloading.json` lists it. The
  bench expects status 4: the firmware's CRC for it is that of an empty correction (`expected-offloading.bin`), and it
  counts as a refused decode. The parser reports it on its own line (`refused decodes (expected status, counted, not
  timed, not mismatches): shot 11233 status 4`), and it is out of every timing column and percentile.
- Plain: the plain model decodes it with status 0, 21 edges, weight 262 (= the fusion minimum; equal to the worker's README).
  `expected-plain.bin` holds that output, and `failures-plain.json` is empty. **Whether the plain firmware also refuses it:**
  the plain firmware has no pre-match completion (the refusal's source in the offloading build: `ComponentTooLarge` comes from
  `prematch::complete`), and its hosted model, which runs the same Rust decoder, decodes it. So the plain firmware should not
  refuse it. The rose run is the check: a status 4 on that shot in the plain run would show as a mismatch (the plain file
  expects status 0) and fail its batch by index, so it cannot pass silently.
- A72: `a72_compare.py` labels shot 11233 `R5 offloading status 4 (refused decode); A72 label a72_reference_only`. It reports
  the A72 result separately if an A72 run exists, and excludes it from the A72 columns. No A72 decode of it has been run.

## 5. Parser: columns, expected statuses, the `pre` fix

`oncore_parse.py RUN.log MANIFEST.json OUT.json --mhz 737` writes `summary.json` and prints `parse.log`:

- **Columns:** `all` (every decoded shot, including empty shots), `nonempty`, and the empty fraction (`empty.fraction`).
- **Per column:** the decode span (headline `solve + readout + prematch`) p50, p99 and max (cycles and ns at the R5
  clock 737 MHz); per-phase p50, p99 and max (pre, solve, readout, prematch, materialize, reset, total); and accelerator
  ops per decode (p50, mean, p99, max).
- **Expected statuses:** a batch fails unless its mismatch and status counters equal the manifest's expected-status
  shots and `first_bad` is the first of them. Expected-status shots are counted (`expected_status_shots`) and excluded
  from the timing statistics. Any other mismatch, status, probe, state or word count fails its batch, named by index.
- **`pre` on empty shots:** the decoder returns before its first stamp, so the firmware's `pre` word is the stamp minus
  the call start, which wraps (about 1.5e9). The parser sets `pre` to 0 for shots with `ops == 0` (the only empty decodes)
  and checks the empty count against the manifest. The firmware is unchanged. Test: a synthetic log with garbage `pre`
  on the 2,746 empty shots gives `pre` p99 = 900.
- Tests on synthetic logs: a clean run passes; a bad probe fails batch 4 by name; a short batch fails batch 2; the
  p5e-3 status-4 batch passes with the expected status; one unexpected mismatch fails batch 5.

## 6. Accelerator accesses per decode (both cores)

- **R5:** `ops` per shot = the decoder's count of 64-bit window operations (one per `read64`, an LDRD pair, and one per
  `write64`, one 32-bit store). The preparation's operations are excluded (`decoder.rs:740`); the reset is included.
  Kept per shot in the results (8 words).
- **A72:** `reads` and `writes` on each `A72_CASE` line = 32-bit MMIO accesses (`CountingWindow`, `mmio.rs:216-241`),
  printed per decode on the first pass of `decode` (one line per shot; `decode.rs:200-206`). A 64-bit register costs the
  A72 two 32-bit reads (and two writes for a 64-bit value). Both include the reset. Current data: the six goldens (REPORT
  §8): A72 reads/writes per decode mean 10.0 / 9.5.
- `src/cpu/r5-service/oncore/a72_compare.py DECODE.log SET_DIR OUT.json` reads the A72 log and writes the same columns:
  decode span (CNTVCT, counter_hz from the log), 32-bit accesses p50/mean/p99/max (reads and writes separately), empty
  fraction. It checks the shot count and the empty count against the set. The A72 prints no per-phase timers, so the
  per-phase columns are R5-only.

## 7. Smoke gates, session and rose commands

`session-oncore.sh.new` (this directory) is generated by `src/cpu/r5-service/oncore/make_session.py` from
`session-mover/session.sh`. Stage 8-oncore, in order, before any timing is read:

1. **Bind gate:** `receipts/bind.log` must show `binding_state=1`, `healthy=1`, `fault=0`; copied to `oncore/bind/`.
2. **Smoke gate:** the first 6 shots of the set (`ONCORE_SMOKE_SHOTS`) run through the bench; the probe must read back and
   the shots must be byte-exact (status 0, or the expected status where the manifest has one).
3. **Timed batches** (`ONCORE_BATCH_SHOTS`, default 1024): `oncore/summary.json`, `parse.log`.

The mover acceptance rule (which required the mover's decode and latency stages) is replaced by the oncore gates:
the acceptance line requires `ONCORE_BIND`, `ONCORE_SMOKE` and `ONCORE` to pass, plus the route, unload and restore
gates. With the firmware override the line reads `ACCEPTANCE DEBUG` (never PASS), as before. The golden runs printed
`ACCEPTANCE FAIL` because the old rule still required the removed mover stages.

Rose-queue commands (one session per variant and p; after your approval; not run). `rose-queue.sh` is at
`r5-camera-ready/rose-queue.sh`; words after the directory go to `env`:

```
# plain (headline), p1e-3
cd /home/theo/research/qshell-project/.build/r5-camera-ready && ./rose-queue.sh /home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench \
  ARTIFACTS_ENV=/home/theo/research/qshell-project/.build/r5-camera-ready/session-mover/artifacts-d9.mover.env \
  R5_DEBUG=1 R5_DEBUG_HALT=0 R5_FW_OVERRIDE_DIR=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/roots/d9-plain-oncore-firmware \
  ONCORE_SET=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/sets/stim-p1e-3 ONCORE_VARIANT=plain \
  ONCORE_BATCH_SHOTS=1024 ONCORE_SMOKE_SHOTS=6 ./session-oncore.sh.new oncore-plain-stim-p1e3-1

# plain (headline), p5e-3
cd /home/theo/research/qshell-project/.build/r5-camera-ready && ./rose-queue.sh /home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench \
  ARTIFACTS_ENV=/home/theo/research/qshell-project/.build/r5-camera-ready/session-mover/artifacts-d9.mover.env \
  R5_DEBUG=1 R5_DEBUG_HALT=0 R5_FW_OVERRIDE_DIR=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/roots/d9-plain-oncore-firmware \
  ONCORE_SET=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/sets/stim-p5e-3 ONCORE_VARIANT=plain \
  ONCORE_BATCH_SHOTS=1024 ONCORE_SMOKE_SHOTS=6 ./session-oncore.sh.new oncore-plain-stim-p5e3-1

# offloading (secondary), p1e-3
cd /home/theo/research/qshell-project/.build/r5-camera-ready && ./rose-queue.sh /home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench \
  ARTIFACTS_ENV=/home/theo/research/qshell-project/.build/r5-camera-ready/session-mover/artifacts-d9.mover-off.env \
  R5_DEBUG=1 R5_DEBUG_HALT=0 R5_FW_OVERRIDE_DIR=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/roots/d9-oncore-firmware \
  R5_FW_OVERRIDE_ALLOW_READONLY_DATA=1 \
  ONCORE_SET=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/sets/stim-p1e-3 ONCORE_VARIANT=offloading \
  ONCORE_BATCH_SHOTS=1024 ONCORE_SMOKE_SHOTS=6 ./session-oncore.sh.new oncore-off-stim-p1e3-1

# offloading (secondary), p5e-3
cd /home/theo/research/qshell-project/.build/r5-camera-ready && ./rose-queue.sh /home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench \
  ARTIFACTS_ENV=/home/theo/research/qshell-project/.build/r5-camera-ready/session-mover/artifacts-d9.mover-off.env \
  R5_DEBUG=1 R5_DEBUG_HALT=0 R5_FW_OVERRIDE_DIR=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/roots/d9-oncore-firmware \
  R5_FW_OVERRIDE_ALLOW_READONLY_DATA=1 \
  ONCORE_SET=/home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/sets/stim-p5e-3 ONCORE_VARIANT=offloading \
  ONCORE_BATCH_SHOTS=1024 ONCORE_SMOKE_SHOTS=6 ./session-oncore.sh.new oncore-off-stim-p5e3-1
```

Dry runs (no board), all four exit 0: `stim-{p1e-3,p5e-3}-{plain,offloading}-dry-2`. Each plans the 6-shot smoke, then
50,000 shots in 49 batches. Plan only: no decode.

**Wall time (measured on the golden runs, then estimated).** `oncore-plain-d9-golden-1`: the whole session took about one
minute (program shell about 25 s; stage 8 six seconds for 12,288 shots in 12 batches). For 50,000 shots the stage is
about 25 s, so each run should take about 1.5-2 minutes. The 1024-shot batch is a size choice, not a limit (the batch
buffer holds 98 KB).

## 8. A72 rerun package

- `a72-sets/stim/stim-p1e-3/` and `a72-sets/stim/stim-p5e-3/`: `cases.defects` (the worker's A72 format, checked: one
  shot per terminator, 50,000 shots, equal to `shots.bin`), `expected.txt`, `graph.json` (the d9 graph, sha `9582b1c0…`).
- Bundle built and rooted: `roots/a72-stim-d9` -> `/nix/store/gm1c41h2nz41vzpvzxnw3cqmfbl32qhw-a72-stim-d9`. It holds both
  sets under `/usr/share/microblossom/sets/stim-p1e-3` and `…/stim-p5e-3`; Image + DTB + initramfs = 46.3 MB, within the
  64 MB host window.
- Command (already run once for the sets; rerun if the sets change):

  ```
  cd /home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench && \
  nix build -L --impure --file ./a72-sets-bundle.nix --out-link roots/a72-stim-d9 \
    --argstr setsDir /home/theo/research/qshell-project/.build/r5-camera-ready/r5-oncore-bench/a72-sets/stim --argstr name a72-stim-d9 --option builders ''
  ```

- The A72 run on the board (after approval): `MB_SHARE=/usr/share/microblossom/sets/stim-p1e-3 MB_OUT=/tmp/a72-stim-p1e-3
  mb-run direct 1` (one pass, so one `A72_CASE` line per shot), then `a72_compare.py /tmp/a72-stim-p1e-3/decode.log
  <set> out.json`. The A72 session's artifacts env for the bundle is not written yet.
- **Blocked:** the A72 offloading side. It needs the offloading A72 d9 image (another worker) and the decoder with the
  zero-defect shortcut and the maxDefects variant (branch `feature/a72-circuit-d9-offloading`, commit `954ab67`, "A72:
  zero-defect shortcut in a decoder variant"). The plain A72 side runs on the existing non-offloading d9 image.

## 9. Open items

1. Rose runs of the Stim batches (§7): the first functional test of the Stim sets on the firmware, including the
   first 2,048 shots. Needs your approval.
2. The worker's RTL co-simulation cross-check (5,000 shots per p, expected ~03:20 UTC; not waited for). The
   expected outputs are already checked against the worker's `expected.bin` (§4.4).
3. The A72 plain run on the Stim sets (§8) and an artifacts env for the bundle.
4. The A72 offloading side (§8, blocked on the worker's decoder and image).
5. The non-dry path of stage 8 has not been exercised on rose beyond the golden runs.
6. The plain headline flags word `0x0029` is inferred (verify pass and RTL bit map), not read from the receipts (§3).
7. The bench firmware is not the mover's production firmware; the override makes the acceptance line `ACCEPTANCE DEBUG`, not PASS.
