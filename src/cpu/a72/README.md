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

The window defaults to `/dev/mem` at `0x4_0012_0000` with a size of `0x4_0000`.
Use `--mmio-dev`, `--mmio-base` and `--mmio-size`, or the environment variables
`MICROBLOSSOM_MMIO_DEV`, `MICROBLOSSOM_MMIO_BASE` and `MICROBLOSSOM_MMIO_SIZE`,
to select another window.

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
