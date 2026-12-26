# Offline gate of the on-core bench readout lever: the six d9 goldens through the software accelerator model.
#
#   nix build --impure --file ./oncore-lever-gate.nix --argstr repo <worktree> --out-link <root>
#
# The d9 service model library is rebuilt with the on-core bench patch (the lever code, cfg oncore_bench) and
# the gate-only model patch (oncore-lever-model.patch: the software accelerator serves the high readout word
# first, as the RTL does; the production model is unchanged). The service model test is built once for lever 0
# (the production readout order) and once for lever 1 (the lever), and run on the six goldens with the semantic
# correction checks. The gate fails unless both pass, every golden's correction edges are identical between the
# two levers (edges_sum, a position-weighted checksum of the output), and the lever changes only the operation
# counts. The output directory holds both logs and the per-golden operation counts.
{
  repo,
  system ? builtins.currentSystem,
  # false: the plain d9 model; true: the offloading d9 model (MICROBLOSSOM_OFFLOADING)
  offloading ? false,
}:
let
  flake = builtins.getFlake "git+file://${repo}";
  packages = flake.packages.${system};
  pkgs = flake.inputs.nixpkgs.legacyPackages.${system};
  prefix = if offloading then "microblossom-circuit-level-d9-offloading" else "microblossom-circuit-level-d9";
  offloadingFlags = if offloading then " -DMICROBLOSSOM_OFFLOADING=1" else "";
  outName = if offloading then "oncore-lever-gate-offloading" else "oncore-lever-gate";
  # The C sources of the service model test (this worktree) with the Coyote provider headers of the pinned input.
  # The production source package is not used: it bundles the armv7r archive, which a host gate does not need.
  coyoteProvider = flake.inputs."coyote-r5-service-provider";
  source = pkgs.runCommand "oncore-lever-gate-source" { } ''
    mkdir -p "$out/coyote/sw/firmware"
    cp ${../service.c} "$out/service.c"
    cp ${../service.h} "$out/service.h"
    cp ${../service_test.c} "$out/service_test.c"
    cp ${../microblossom_schema.h} "$out/microblossom_schema.h"
    cp ${../qshell_abi_generated.h} "$out/qshell_abi_generated.h"
    cp ${../../r5-service-rust/include/microblossom_rust_service.h} "$out/microblossom_rust_service.h"
    cp -r ${coyoteProvider}/sw/firmware/coprocessor "$out/coyote/sw/firmware/"
  '';
  contractRoot = "${packages."${prefix}-r5-service-contract"}/share/microblossom/r5-service/circuit-level-d9-v1";
  # The service header of the Rust archive: the same file the archive installs (no archive build is needed here).
  rustHeaders = ../../r5-service-rust/include;
  bench = (packages."${prefix}-r5-rust-service-model-library").overrideAttrs (old: {
    pname = "${prefix}-oncore-lever-model-library";
    postPatch = (old.postPatch or "") + ''
      patch -p1 < ${../../r5-service-rust/oncore-bench.patch}
      patch -p1 < ${./oncore-lever-model.patch}
    '';
    RUSTFLAGS = "--cfg oncore_bench " + old.RUSTFLAGS;
  });
  gateWith =
    name: lever: extra:
    pkgs.runCommand name { nativeBuildInputs = [ pkgs.stdenv.cc ]; } ''
      identity_flags=""
      for index in $(seq 0 7); do
        identity_flags="$identity_flags -DCYT_PROVIDER_IDENTITY_WORD_$index=0"
      done
      cc -std=c11 -Wall -Wextra -Werror $identity_flags \
        -DMICROBLOSSOM_RUST_DECODER_LINKED=1 -DMICROBLOSSOM_RUST_SOFTWARE_ACCELERATOR_LINKED=1 \
        -DMICROBLOSSOM_SERVICE_MODEL=1 -DMICROBLOSSOM_BENCH_HOST_LEVER=${toString lever}${offloadingFlags} ${extra} \
        -I${rustHeaders} \
        -I${source}/coyote/sw/firmware/coprocessor -I${source} -I${contractRoot} \
        ${source}/service.c ${source}/service_test.c \
        ${bench}/lib/libmicroblossom_r5_service.a -lpthread -ldl -lm -o service-test
      ./service-test > service-test.log
      grep -F 'MICROBLOSSOM_BENCH_HOST_LEVER_PASS lever=${toString lever}' service-test.log >/dev/null
      test "$(grep -c '^MICROBLOSSOM_BENCH_HOST_EDGES' service-test.log)" = 6
      test "$(grep -c '^MICROBLOSSOM_R5_PRODUCTION_TRACE' service-test.log)" = 6
      mkdir -p $out
      cp service-test.log $out/
    '';
  gate = lever: gateWith "oncore-lever-gate-lever${toString lever}" lever "";
  # Lever 4 verify: the skipped readout is performed and must report no obstacle (MICROBLOSSOM_BENCH_VERIFY).
  verify4 = gateWith "oncore-lever-verify-lever4" 4 "-DMICROBLOSSOM_BENCH_HOST_VERIFY=1";
  # The window accesses of each golden at lever 0 (printed by the host test under MICROBLOSSOM_BENCH_HOST_TRACE).
  trace = gateWith "oncore-lever-trace" 0 "-DMICROBLOSSOM_BENCH_HOST_TRACE=1";
  # The levers compared with lever 0: the bitmask values (1 skip-low, 2 keep-growth, 4 skip-final, combinations).
  levers = [ 1 2 4 5 6 7 ];
in
pkgs.runCommand outName { nativeBuildInputs = [ pkgs.diffutils pkgs.gnugrep pkgs.gnused ]; } ''
  mkdir -p $out
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 0}/service-test.log > $out/edges-lever0.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 0}/service-test.log > $out/trace-lever0.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever0.txt > $out/shape0.txt
  cp ${gate 0}/service-test.log $out/service-test-lever0.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 1}/service-test.log > $out/edges-lever1.txt
  cmp $out/edges-lever0.txt $out/edges-lever1.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 1}/service-test.log > $out/trace-lever1.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever1.txt > $out/shape1.txt
  cmp $out/shape0.txt $out/shape1.txt
  cp ${gate 1}/service-test.log $out/service-test-lever1.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 2}/service-test.log > $out/edges-lever2.txt
  cmp $out/edges-lever0.txt $out/edges-lever2.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 2}/service-test.log > $out/trace-lever2.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever2.txt > $out/shape2.txt
  cmp $out/shape0.txt $out/shape2.txt
  cp ${gate 2}/service-test.log $out/service-test-lever2.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 4}/service-test.log > $out/edges-lever4.txt
  cmp $out/edges-lever0.txt $out/edges-lever4.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 4}/service-test.log > $out/trace-lever4.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever4.txt > $out/shape4.txt
  cmp $out/shape0.txt $out/shape4.txt
  cp ${gate 4}/service-test.log $out/service-test-lever4.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 5}/service-test.log > $out/edges-lever5.txt
  cmp $out/edges-lever0.txt $out/edges-lever5.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 5}/service-test.log > $out/trace-lever5.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever5.txt > $out/shape5.txt
  cmp $out/shape0.txt $out/shape5.txt
  cp ${gate 5}/service-test.log $out/service-test-lever5.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 6}/service-test.log > $out/edges-lever6.txt
  cmp $out/edges-lever0.txt $out/edges-lever6.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 6}/service-test.log > $out/trace-lever6.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever6.txt > $out/shape6.txt
  cmp $out/shape0.txt $out/shape6.txt
  cp ${gate 6}/service-test.log $out/service-test-lever6.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 7}/service-test.log > $out/edges-lever7.txt
  cmp $out/edges-lever0.txt $out/edges-lever7.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 7}/service-test.log > $out/trace-lever7.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever7.txt > $out/shape7.txt
  cmp $out/shape0.txt $out/shape7.txt
  cp ${gate 7}/service-test.log $out/service-test-lever7.log
  cp ${trace}/service-test.log $out/mmio-trace-lever0.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_SKIP' ${verify4}/service-test.log > $out/skip-verify-lever4.txt
  cat $out/skip-verify-lever4.txt
  grep -q 'violations=0$' $out/skip-verify-lever4.txt
  grep -q 'checks=[1-9]' $out/skip-verify-lever4.txt
  cp ${verify4}/service-test.log $out/service-test-verify-lever4.log
  echo "GATE PASS: six goldens pass at levers 0 and ${toString (builtins.length levers)} other values; correction edges identical to lever 0; lever 4 skip points report no obstacle (verify); only operation counts differ" > $out/RESULT.txt
  cat $out/RESULT.txt
