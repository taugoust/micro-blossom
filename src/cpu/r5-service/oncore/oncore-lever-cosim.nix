# RTL co-simulation of the on-core bench levers: the production co-sim (flake r5-rtl-cosim: the R5 decoder against the
# generated accelerator RTL through Verilator, with its corpus and random syndromes) runs once per lever, on the same
# syndromes, through the same simulated RTL. The base check (lever 0, the production decode) runs first; the lever runs
# follow it in the same derivation, each with its own Verilator session.
#
#   nix build --impure --file ./oncore-lever-cosim.nix --argstr repo <worktree> \
#     --argstr stimShots <run package>/sets/stim-p1e-3/shots.bin --out-link <root>
#
# The bench decoder patch (oncore-bench.patch) and the co-sim patch (oncore-lever-cosim.patch: the lever and the verify
# mode from the environment, Stim shots from a shots.bin) are applied to the flake's co-sim source. The check fails
# unless the base and every lever run pass their co-sim assertions (minimum weight, RTL parity, mismatches 0), every
# lever's per-syndrome status, corrections and defects equal lever 0's (compare-levers.py), and the lever-4 verify run
# performs skipped readouts only where they report no obstacle (violations 0, checks > 0).
{
  repo,
  system ? builtins.currentSystem,
  stimShots,
  stimLimit ? "1000",
  # the lever runs after the base (lever 0): feature bits (1 skip-low, 2 keep-growth, 4 defer, 8 skip-final, 16 skip the
  # final readout's reads only); 3 is lever id 9 (skip-low and keep-growth), 19 is lever id 10 (the plain bench default)
  levers ? [
    1
    2
    3
    4
    8
    16
    19
    51
  ],
  # verify runs (the skipped readouts are performed and must report no obstacle): feature bits with a skip
  verifyLevers ? [
    8
    19
  ],
}:
let
  flake = builtins.getFlake "git+file://${repo}";
  packages = flake.packages.${system};
  pkgs = flake.inputs.nixpkgs.legacyPackages.${system};
  base = packages."microblossom-circuit-level-d9-r5-rtl-cosim";
  # the Stim shot file, copied into the store (a plain string path is not visible to the build)
  shotsFile = builtins.path {
    path = /. + stimShots;
    name = "stim-shots.bin";
  };
  leverRun = lever: ''
    export MICROBLOSSOM_BENCH_HOST_LEVER=${toString lever} MICROBLOSSOM_BENCH_VERIFY=0
    export MICROBLOSSOM_R5_COSIM_OUT="$TMPDIR/cosim-lever${toString lever}"
    cargo test --profile release --locked --lib rtl_cosim -- --ignored --nocapture 2>&1 | tee cosim-lever${toString lever}.log
    grep -E '^MICROBLOSSOM_R5_COSIM .* mismatches=0 ' cosim-lever${toString lever}.log >/dev/null
    grep -E '^MICROBLOSSOM_BENCH_COSIM lever=${toString lever} verify=0 ' cosim-lever${toString lever}.log >/dev/null
  '';
  verifyRun = lever: ''
    export MICROBLOSSOM_BENCH_HOST_LEVER=${toString lever} MICROBLOSSOM_BENCH_VERIFY=1
    export MICROBLOSSOM_R5_COSIM_OUT="$TMPDIR/cosim-lever${toString lever}-verify"
    cargo test --profile release --locked --lib rtl_cosim -- --ignored --nocapture 2>&1 | tee cosim-lever${toString lever}-verify.log
    grep -E '^MICROBLOSSOM_R5_COSIM .* mismatches=0 ' cosim-lever${toString lever}-verify.log >/dev/null
    grep -E '^MICROBLOSSOM_BENCH_COSIM lever=${toString lever} verify=1 checks=[1-9][0-9]* violations=0 ' cosim-lever${toString lever}-verify.log >/dev/null
  '';
in
base.overrideAttrs (old: {
  pname = "microblossom-circuit-level-d9-oncore-lever-cosim";
  nativeBuildInputs = (old.nativeBuildInputs or [ ]) ++ [ pkgs.python3 ];
  postPatch = (old.postPatch or "") + ''
    patch -p1 < ${../../r5-service-rust/oncore-bench.patch}
    patch -d ../blossom-nostd -p1 < ${../../r5-service-rust/oncore-bench-primal.patch}
    patch -p1 < ${./oncore-lever-cosim.patch}
  '';
  # The skip code of lever 12 and 13 (cfg oncore_skip_same_speed) is in this build: the levers 12 and 13 runs need it.
  RUSTFLAGS = "--cfg oncore_bench --cfg oncore_skip_same_speed " + old.RUSTFLAGS;
  checkPhase =
    old.checkPhase
    + ''

      # The lever runs. The base run above is lever 0 with the production decode; its environment is kept.
      export MICROBLOSSOM_R5_COSIM_SHOTS=${shotsFile} MICROBLOSSOM_R5_COSIM_SHOT_LIMIT=${stimLimit}
      # Lever 0 on the same syndromes (with the Stim shots): the base of the comparison.
      ${leverRun 0}
      ${pkgs.lib.concatMapStringsSep "\n" leverRun levers}
      ${pkgs.lib.concatMapStringsSep "\n" verifyRun verifyLevers}
      python3 ${./compare-levers.py} "$TMPDIR" --base cosim-lever0 ${pkgs.lib.concatMapStringsSep " " (l: "cosim-lever${toString l}") levers} ${pkgs.lib.concatMapStringsSep " " (l: "cosim-lever${toString l}-verify") verifyLevers} | tee compare.txt
    '';
  installPhaseCommand = (old.installPhaseCommand or "") + ''
    for d in "$TMPDIR"/cosim-lever*; do cp -R "$d" "$out/"; done
    cp cosim-lever*.log compare.txt "$out/"
  '';
})
