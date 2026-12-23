# MicroBlossom on the Versal Cortex-A72 (Linux userspace)

`microblossom-a72` runs the embedded MicroBlossom primal module (`../embedded`,
`../blossom-nostd`) as a static AArch64 Linux program. It drives the accelerator
through its register window using only aligned 32-bit loads and stores. A 64-bit
register is accessed as two 32-bit words, low word first. The accelerator must
therefore be generated with the 32-bit bus register map (`AxiLite4Bus32`). The
program checks the hardware flags and refuses to run on a 64-bit-bus build.

```sh
nix build .#microblossom-a72        # result/bin/microblossom-a72 (aarch64, static)

# on the board (root, or a device node that exposes the window)
microblossom-a72 --mmio-base 0x400120000 --mmio-size 0x40000 info
microblossom-a72 --mmio-base 0x400120000 decode cases.defects
```

The window defaults to vFPGA 0's user window in Coyote's shell control window,
`0x4_0012_0000`, with a size of `0x4_0000`. Use `--mmio-dev`, `--mmio-base` and
`--mmio-size`, or the environment variables `MICROBLOSSOM_MMIO_DEV`,
`MICROBLOSSOM_MMIO_BASE` and `MICROBLOSSOM_MMIO_SIZE`, to select another window.

Mapping: by default the decoder maps the window through `/dev/vfpga-user`, the
A72 kernel's Device-nGnRE window (posted writes, Coyote's `coyote,mmio-window`
driver), and falls back to the strict `/dev/mem` when that node is missing or
does not map the window (`A72_MAPPING_FALLBACK`). An explicit `--mmio-dev` is
used as given. `A72_MAPPING` reports the mapping in effect.

Control path: `--mmio-window direct` (`MICROBLOSSOM_MMIO_WINDOW`) uses Coyote's
direct A72 control window (`EN_APU_DIRECT_CTRL`): vFPGA `--vfpga N`'s user window
at `0x4_1012_0000 + N * 0x4_0000`, one clock crossing away instead of the shell's
control interconnect (about 140 ns per read instead of 440 ns on rose). The
decoder first reads the window's identity word at `0x4_1000_0000` through
`/dev/mem` and uses the shell window if it is not `"APUC"`, version 1 or later.
An image without the direct window does not answer that read, so select
`direct` only for images that may have it. `A72_WINDOW` reports the path in
effect.

`--mmio-socket unix:PATH` forwards each 32-bit access to a host bridge instead
(`microblossom_a72_mmio_bridge` in `../blossom`). The bridge serves an RTL
simulation of the accelerator. The end-to-end simulation runs the AArch64 binary
under `qemu-aarch64` against Verilator and checks every decode against serial
minimum-weight perfect matching:

```sh
nix run .#microblossom-a72-sim-e2e -- --cases 200
nix build .#checks.x86_64-linux.a72-sim-e2e
```

`decode` prints one `A72_CASE` line per syndrome. Each line has the matching and
the count of 32-bit MMIO reads and writes for loading, solving and resetting.
It also prints the time of each decode in CPU counter ticks (CNTVCT on the
A72). `--repeat N` decodes the set N times; later passes must reproduce the
first, and `A72_LATENCY` gives the min, p50, p99 and max over all decodes.

## In a Coyote vFPGA

`src/a72/coyote` is the accelerator as the vFPGA of a Coyote V80 shell with the
A72. The A72 and the host reach it through the vFPGA's 64 KiB user control
window: 0x4_0012_0000 on the A72, BAR4+0x120000 on the host. A bridge folds
the accelerator's 256 KiB register map into that window, so the readout block
appears at 0x8000:

```sh
microblossom-a72 --mmio-base 0x400120000 --mmio-size 0x10000 --readout-base 0x8000 \
  --repeat 500 decode cases.defects
```

The simulation uses the same accelerator configuration and the same folded
window, and checks that the simulated RTL is the vFPGA's RTL. The vFPGA built
with Coyote's A72 example (`legacyPackages.<system>.microblossom-a72-coyote-application`)
needs a coyote-nix with `v80Apu.mkApplication` and a Coyote with A72 support,
given with `--override-input`.

## Layer fusion

An accelerator generated with `--support-layer-fusion --support-load-stall-emulator`
(`microblossom-a72-lattice-surgery-layer-fusion-*`, `microblossom-a72-circuit-level-d3-layer-fusion-*`)
keeps the vertices of every measurement round virtual until the round is loaded
(`LoadDefectsExternal`). `decode` then needs the graph's layer table
(`microblossom_a72_reference layers GRAPH.json layers.txt`), given with `--layers`.
Without `--layer-fusion` every round is loaded before solving (batch decoding).

`--layer-fusion` decodes the way MicroBlossom measures its latency. The defects
of a syndrome are staged in the accelerator first. The decoder reads the
accelerator's timer, and the load-stall emulator releases round `k` at
`arrival + k * interval` (`--arrival-delay-ns`, default 1000; `--round-interval-ns`,
default 1000). The decoder loads each round as soon as it arrives, fuses it in
the primal module and solves; rounds that have arrived while it was solving are
fused together before the next solve (`--single-fusion` disables that). Two
latencies are reported, both on the accelerator's timer (`--timer-hz`):

- `A72_LATENCY phase=last_round`: from the arrival of the last round to the
  decode result (the last `FindObstacle` that reports no obstacle). This is
  MicroBlossom's latency.
- `A72_LATENCY phase=total`: from the arrival of the first round to the result.
- `A72_LATENCY phase=last_round_cpu` (modeled time only): from the arrival of
  the last round until the CPU has read out the matching.

`A72_CASE` lines add `fusion_steps`, `latency_cycles`, `total_cycles`,
`last_load_delay_cycles` (how long after its arrival the last round was loaded)
and, with modeled time, `cpu_latency_ns`. The decoder decides which rounds have
arrived with its own clock, aligned to the middle of its (three-word) read of
the accelerator's timer.

```sh
microblossom-a72 --mmio-base 0x400120000 --mmio-size 0x10000 --readout-base 0x8000 \
  --timer-hz 250e6 --layers layers.txt --layer-fusion --repeat 100 decode cases.defects
```

In simulation, `--model-time READ_NS,WRITE_NS,CYCLE_NS` (the default of the
layer-fusion simulations is rose run r02's fit, `362.0,153.3,4`) makes the
bridge run the simulated accelerator on a modeled A72 timeline. Each read costs
`READ_NS` plus its bus transaction, each posted write `WRITE_NS`, and the
simulation idles until the next access is issued. The accelerator's timer, the
round arrivals and the A72's own timestamps then measure modeled time:

```sh
nix run .#microblossom-a72-lattice-surgery-layer-fusion-sim-e2e -- --layer-fusion \
  --cases-file cases.defects --decode-arg --round-interval-ns --decode-arg 1000
```
