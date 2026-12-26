# Offline gate of the on-core bench levers: the six d9 goldens through the software accelerator model.
#
#   nix build --impure --file ./oncore-lever-gate.nix --argstr repo <worktree> --out-link <root>
#
# The d9 service model library is rebuilt with the on-core bench patches (the decoder and the primal lever 3, cfg
# oncore_bench) and the gate-only model patch (oncore-lever-model.patch: the software accelerator serves the high readout
# word first, as the RTL does; the production model is unchanged). The service model test is built once for lever 0
# (the production order) and once per lever id 1..11 (feature bits: service.c oncore_lever_features), and run on the six
# goldens with the semantic correction checks. The gate fails unless every lever passes, every golden's correction edges
# are identical to lever 0's, the readout trace shape is the same (only operation counts differ), and lever 4's skips report
# no obstacle when the skipped readout is performed (the verify run).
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
      patch -d ../blossom-nostd -p1 < ${../../r5-service-rust/oncore-bench-primal.patch}
      patch -p1 < ${./oncore-lever-model.patch}
    '';
    # The skip code of levers 12 to 14 (cfg oncore_skip_same_speed) is in this library: they need it.
    RUSTFLAGS = "--cfg oncore_bench --cfg oncore_skip_same_speed " + old.RUSTFLAGS;
  });
  # lever id -> feature bits (service.c oncore_lever_features). Bits: 1 skip-low, 2 keep-growth, 4 defer, 8 skip-final.
  features = [
    0
    1
    2
    4
    8
    9
    10
    12
    16
    3
    19
    51
    64
    83
    211
  ];
  # The fixed-lever build's library (MICROBLOSSOM_ONCORE_FIXED_MASK: the lever-10 bits are a constant).
  benchFixed = bench.overrideAttrs (old: {
    pname = "${prefix}-oncore-lever10-model-library";
    MICROBLOSSOM_ONCORE_FIXED_MASK = "19";
  });
  gateWith = gateWithLibrary bench;
  gateWithLibrary =
    library: name: mask: extra:
    pkgs.runCommand name { nativeBuildInputs = [ pkgs.stdenv.cc ]; } ''
      identity_flags=""
      for index in $(seq 0 7); do
        identity_flags="$identity_flags -DCYT_PROVIDER_IDENTITY_WORD_$index=0"
      done
      cc -std=c11 -Wall -Wextra -Werror $identity_flags \
        -DMICROBLOSSOM_RUST_DECODER_LINKED=1 -DMICROBLOSSOM_RUST_SOFTWARE_ACCELERATOR_LINKED=1 \
        -DMICROBLOSSOM_SERVICE_MODEL=1 -DMICROBLOSSOM_BENCH_HOST_LEVER=${toString mask}${offloadingFlags} ${extra} \
        -I${rustHeaders} \
        -I${source}/coyote/sw/firmware/coprocessor -I${source} -I${contractRoot} \
        ${source}/service.c ${source}/service_test.c \
        ${library}/lib/libmicroblossom_r5_service.a -lpthread -ldl -lm -o service-test
      ./service-test > service-test.log
      grep -F 'MICROBLOSSOM_BENCH_HOST_LEVER_PASS lever=${toString mask}' service-test.log >/dev/null
      test "$(grep -c '^MICROBLOSSOM_BENCH_HOST_EDGES' service-test.log)" = 6
      test "$(grep -c '^MICROBLOSSOM_R5_PRODUCTION_TRACE' service-test.log)" = 6
      mkdir -p $out
      cp service-test.log $out/
    '';
  # the lever id's run (id 0 is the production decode)
  gate = id: gateWith "oncore-lever-gate-lever${toString id}" (builtins.elemAt features id) "";
  # Lever 4 verify: the skipped readout is performed and must report no obstacle (MICROBLOSSOM_BENCH_VERIFY).
  verify4 = gateWith "oncore-lever-verify-lever4" (builtins.elemAt features 4) "-DMICROBLOSSOM_BENCH_HOST_VERIFY=1";
  # Lever 10 verify (skip the final readout's reads, with keep-growth): the same check for feature 16.
  verify10 = gateWith "oncore-lever-verify-lever10" (builtins.elemAt features 10) "-DMICROBLOSSOM_BENCH_HOST_VERIFY=1";
  # The fixed-lever library at lever 10's bits: its decodes must be lever 10's, operation counts included.
  fixed10 = gateWithLibrary benchFixed "oncore-lever-gate-fixed10" 19 "";
  fixed10verify = gateWithLibrary benchFixed "oncore-lever-verify-fixed10" 19 "-DMICROBLOSSOM_BENCH_HOST_VERIFY=1";
  # The fixed-lever library at lever 13's bits (19 | 64, the skip code as a constant).
  benchFixed13 = bench.overrideAttrs (old: {
    pname = "${prefix}-oncore-lever13-model-library";
    MICROBLOSSOM_ONCORE_FIXED_MASK = "83";
  });
  fixed13 = gateWithLibrary benchFixed13 "oncore-lever-gate-fixed13" 83 "";
  # The fixed-lever library at lever 14's bits (19 | 64 | 128: the skip as a per-decode decision by defect count).
  benchFixed14 = bench.overrideAttrs (old: {
    pname = "${prefix}-oncore-lever14-model-library";
    MICROBLOSSOM_ONCORE_FIXED_MASK = "211";
  });
  fixed14 = gateWithLibrary benchFixed14 "oncore-lever-gate-fixed14" 211 "";
  # The window accesses of each golden at lever 0 (printed by the host test under MICROBLOSSOM_BENCH_HOST_TRACE).
  trace = gateWith "oncore-lever-trace" 0 "-DMICROBLOSSOM_BENCH_HOST_TRACE=1";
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
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 3}/service-test.log > $out/edges-lever3.txt
  cmp $out/edges-lever0.txt $out/edges-lever3.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 3}/service-test.log > $out/trace-lever3.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever3.txt > $out/shape3.txt
  cmp $out/shape0.txt $out/shape3.txt
  cp ${gate 3}/service-test.log $out/service-test-lever3.log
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
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 8}/service-test.log > $out/edges-lever8.txt
  cmp $out/edges-lever0.txt $out/edges-lever8.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 8}/service-test.log > $out/trace-lever8.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever8.txt > $out/shape8.txt
  cmp $out/shape0.txt $out/shape8.txt
  cp ${gate 8}/service-test.log $out/service-test-lever8.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 9}/service-test.log > $out/edges-lever9.txt
  cmp $out/edges-lever0.txt $out/edges-lever9.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 9}/service-test.log > $out/trace-lever9.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever9.txt > $out/shape9.txt
  cmp $out/shape0.txt $out/shape9.txt
  cp ${gate 9}/service-test.log $out/service-test-lever9.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 10}/service-test.log > $out/edges-lever10.txt
  cmp $out/edges-lever0.txt $out/edges-lever10.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 10}/service-test.log > $out/trace-lever10.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever10.txt > $out/shape10.txt
  cmp $out/shape0.txt $out/shape10.txt
  cp ${gate 10}/service-test.log $out/service-test-lever10.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 11}/service-test.log > $out/edges-lever11.txt
  cmp $out/edges-lever0.txt $out/edges-lever11.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 11}/service-test.log > $out/trace-lever11.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever11.txt > $out/shape11.txt
  cmp $out/shape0.txt $out/shape11.txt
  cp ${gate 11}/service-test.log $out/service-test-lever11.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 12}/service-test.log > $out/edges-lever12.txt
  cmp $out/edges-lever0.txt $out/edges-lever12.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 12}/service-test.log > $out/trace-lever12.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever12.txt > $out/shape12.txt
  cmp $out/shape0.txt $out/shape12.txt
  cp ${gate 12}/service-test.log $out/service-test-lever12.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 13}/service-test.log > $out/edges-lever13.txt
  cmp $out/edges-lever0.txt $out/edges-lever13.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 13}/service-test.log > $out/trace-lever13.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever13.txt > $out/shape13.txt
  cmp $out/shape0.txt $out/shape13.txt
  cp ${gate 13}/service-test.log $out/service-test-lever13.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${gate 14}/service-test.log > $out/edges-lever14.txt
  cmp $out/edges-lever0.txt $out/edges-lever14.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${gate 14}/service-test.log > $out/trace-lever14.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-lever14.txt > $out/shape14.txt
  cmp $out/shape0.txt $out/shape14.txt
  cp ${gate 14}/service-test.log $out/service-test-lever14.log
  cp ${trace}/service-test.log $out/mmio-trace-lever0.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_SKIP' ${verify4}/service-test.log > $out/skip-verify-lever4.txt
  cat $out/skip-verify-lever4.txt
  grep -q 'violations=0$' $out/skip-verify-lever4.txt
  grep -q 'checks=[1-9]' $out/skip-verify-lever4.txt
  cp ${verify4}/service-test.log $out/service-test-verify-lever4.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_SKIP' ${verify10}/service-test.log > $out/skip-verify-lever10.txt
  cat $out/skip-verify-lever10.txt
  grep -q 'violations=0$' $out/skip-verify-lever10.txt
  grep -q 'checks=[1-9]' $out/skip-verify-lever10.txt
  cp ${verify10}/service-test.log $out/service-test-verify-lever10.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${fixed10}/service-test.log > $out/edges-fixed10.txt
  cmp $out/edges-lever0.txt $out/edges-fixed10.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${fixed10}/service-test.log > $out/trace-fixed10.txt
  cmp $out/trace-lever10.txt $out/trace-fixed10.txt
  cp ${fixed10}/service-test.log $out/service-test-fixed10.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_SKIP' ${fixed10verify}/service-test.log > $out/skip-verify-fixed10.txt
  cat $out/skip-verify-fixed10.txt
  grep -q 'violations=0$' $out/skip-verify-fixed10.txt
  grep -q 'checks=[1-9]' $out/skip-verify-fixed10.txt
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${fixed13}/service-test.log > $out/edges-fixed13.txt
  cmp $out/edges-lever0.txt $out/edges-fixed13.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${fixed13}/service-test.log > $out/trace-fixed13.txt
  sed -E 's/ operations=[0-9]+ reads=[0-9]+ writes=[0-9]+//' $out/trace-fixed13.txt > $out/shape-fixed13.txt
  cmp $out/shape0.txt $out/shape-fixed13.txt
  cp ${fixed13}/service-test.log $out/service-test-fixed13.log
  grep -h '^MICROBLOSSOM_BENCH_HOST_EDGES' ${fixed14}/service-test.log > $out/edges-fixed14.txt
  cmp $out/edges-lever0.txt $out/edges-fixed14.txt
  grep -h '^MICROBLOSSOM_R5_PRODUCTION_TRACE' ${fixed14}/service-test.log > $out/trace-fixed14.txt
  cmp $out/trace-lever14.txt $out/trace-fixed14.txt
  cp ${fixed14}/service-test.log $out/service-test-fixed14.log
  echo "GATE PASS: six goldens pass at lever 0 and levers 1-11 and 12-14; the fixed lever-10 library equals lever 10 (operation counts included), the fixed lever-13 library equals lever 13 in edges and trace shape, and the fixed lever-14 library equals lever 14 (operation counts included); correction edges identical to lever 0; trace shapes identical; lever-4 and lever-10 skips report no obstacle (verify); only operation counts differ" > $out/RESULT.txt
  cat $out/RESULT.txt
''
