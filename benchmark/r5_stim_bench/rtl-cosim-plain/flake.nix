{
  # RTL co-simulation of Stim syndromes on the circuit-level d9 PLAIN (non-offloading) image RTL.
  #
  # Same harness as the session's plain d9 co-simulation (rtl-cosim/flake.nix, microblossom 599b4ae,
  # simulator c6690f3, supportOffloading = false): the RTL is microblossom-circuit-level-d9-rtl, and the
  # harness shims (rtl_cosim.rs, Cargo files and the visibility patches) come from the session's
  # rtl-cosim/shims directory. One change: stim-syndromes.patch (applied after the shims) lets the harness
  # decode the shots of a cases.defects file (MICROBLOSSOM_R5_COSIM_SYNDROMES), recorded as kind "stim".
  #
  # Impure inputs (absolute paths): STIM_COSIM_CASES=/abs/cases.defects STIM_COSIM_SHIMS=/abs/shims
  #   nix build --impure path:DIR#rtl-cosim-plain-d9-stim
  description = "R5 plain RTL co-simulation of Stim syndromes (circuit-level d9 plain image RTL)";

  inputs = {
    microblossom.url = "git+file:///home/theo/.worktrees/microblossom/perf-r5-decode-compute?ref=perf/r5-decode-compute-direct&rev=599b4ae4d098bd3006b5e7227b2478635c223422";
    simulator.url = "git+file:///home/theo/research/qshell-project/microblossom?ref=fix/sim-max-growable-pipeline-latency&rev=c6690f378575bdabba66a12b9870e77b8c76dc5e";
    simulator.inputs.nixpkgs.follows = "microblossom/nixpkgs";
    nixpkgs.follows = "microblossom/nixpkgs";
    crane.follows = "microblossom/crane";
    fenix.follows = "microblossom/fenix";
  };

  outputs =
    {
      self,
      nixpkgs,
      crane,
      fenix,
      microblossom,
      simulator,
    }:
    let
      system = "x86_64-linux";
      pkgs = import nixpkgs { inherit system; };
      mb = microblossom.packages.${system};
      rustManifestSha256 = "sha256-R2zRGLfpNU1h0eHjWkzsSSOQ5brgxA++DAe5i891Lyg=";
      rustToolchain = fenix.packages.${system}.fromToolchainFile {
        file = "${microblossom}/src/cpu/blossom/rust-toolchain.toml";
        sha256 = rustManifestSha256;
      };
      r5RustTargetToolchain = fenix.packages.${system}.targets.armv7r-none-eabi.toolchainOf {
        channel = "nightly";
        date = "2023-11-16";
        sha256 = rustManifestSha256;
      };
      r5RustToolchain = fenix.packages.${system}.combine [
        rustToolchain
        r5RustTargetToolchain.rust-std
      ];
      r5CraneLib = (crane.mkLib pkgs).overrideToolchain r5RustToolchain;

      shimsDir = builtins.path {
        path = /. + builtins.getEnv "STIM_COSIM_SHIMS";
        name = "stim-cosim-shims";
      };

      # The plain source with the session's harness shims, then the Stim syndrome input.
      mkSource =
        withSimClient:
        pkgs.runCommand "microblossom-stim-plain-cosim-src" { nativeBuildInputs = [ pkgs.patch ]; } ''
          cp -r ${microblossom} "$out"
          chmod -R u+w "$out"
          cd "$out"
          cp ${shimsDir}/rtl_cosim.rs src/cpu/r5-service-rust/src/rtl_cosim.rs
          cp ${shimsDir}/Cargo.toml src/cpu/r5-service-rust/Cargo.toml
          cp ${shimsDir}/Cargo.lock src/cpu/r5-service-rust/Cargo.lock
          patch -p1 < ${shimsDir}/lib.rs.patch
          patch -p1 < ${shimsDir}/callback_oracle.rs.patch
          ${pkgs.lib.optionalString withSimClient "patch -p1 < ${shimsDir}/simulation_tcp_client.rs.patch"}
          patch -p1 < ${./stim-syndromes.patch}
        '';

      mkCosim =
        graph:
        {
          src,
          scala,
          simulatorRev,
          syndromes,
        }:
        let
          circuit = "circuit-level-${graph}";
          graphId = "${circuit}-v1";
          rtl = mb."microblossom-${circuit}-rtl";
          fixture = mb."microblossom-${circuit}-graph";
          contract = mb."microblossom-${circuit}-r5-service-contract";
          correctionTable = mb."microblossom-${circuit}-r5-correction-table";
          verilator = mb.verilator-5_014;
          manifest = builtins.fromJSON (builtins.readFile "${rtl}/share/microblossom/rtl/${graphId}/rtl-manifest.json");
          cosimConfig = {
            broadcastDelay = manifest.timing.broadcastDelay;
            convergecastDelay = manifest.timing.convergecastDelay;
            maxGrowablePipelineLatency = manifest.timing.maxGrowablePipelineLatency;
            injectRegisters = manifest.timing.injectedRegisters;
            supportOffloading = false;
          };
        in
        r5CraneLib.mkCargoDerivation {
          pname = "microblossom-${circuit}-r5-rtl-cosim-stim-plain";
          version = "0.1.0";
          src = src;
          cargoLock = "${src}/src/cpu/r5-service-rust/Cargo.lock";
          cargoArtifacts = null;
          strictDeps = true;
          nativeBuildInputs = [
            pkgs.coreutils
            pkgs.gnumake
            pkgs.jdk11
            pkgs.stdenv.cc
            verilator
          ];
          postUnpack = ''
            sourceRoot="$sourceRoot/src/cpu/r5-service-rust"
          '';
          MICROBLOSSOM_R5_GRAPH_MODULE = "${contract}/share/microblossom/r5-service/${graphId}/microblossom_graph.rs";
          MICROBLOSSOM_R5_CORRECTION_TABLE = "${correctionTable}/microblossom_correction_table.bin";
          MICROBLOSSOM_SKIP_CBINDGEN = "1";
          RUSTFLAGS = "--remap-path-prefix=${src}=.";
          buildPhaseCargoCommand = "cargo test --profile release --locked --lib --no-run";
          doCheck = true;
          checkPhaseCargoCommand = ''
            export JAVA=${pkgs.jdk11}/bin/java
            export MICROBLOSSOM_SCALA_JAR=${scala}/share/java/microblossom.jar
            export MICROBLOSSOM_SIM_WORKDIR="$TMPDIR/sim"
            export MICROBLOSSOM_JAVA_HEAP=16G
            export NO_WAVEFORM=1 NO_DEBUGGER_FILES=1
            export MICROBLOSSOM_R5_COSIM_GRAPH=${fixture}/share/microblossom/fixtures/${graphId}/graph.json
            export MICROBLOSSOM_R5_COSIM_RTL=${rtl}/share/microblossom/rtl/${graphId}/MicroBlossomBus.v
            export MICROBLOSSOM_R5_COSIM_CONFIG='${builtins.toJSON cosimConfig}'
            export MICROBLOSSOM_R5_COSIM_CASES=0
            export MICROBLOSSOM_R5_COSIM_RATE=0.0
            export MICROBLOSSOM_R5_COSIM_SEED=1
            export MICROBLOSSOM_R5_COSIM_SYNDROMES=${syndromes}
            export MICROBLOSSOM_R5_COSIM_OUT="$TMPDIR/cosim-out"
            mkdir -p "$MICROBLOSSOM_SIM_WORKDIR"
            cargo test --profile release --locked --lib rtl_cosim -- \
              --ignored --nocapture 2>&1 | tee cosim.log
            grep -E '^MICROBLOSSOM_R5_COSIM_RTL_PARITY identical ' cosim.log >/dev/null
            grep -E '^MICROBLOSSOM_R5_COSIM .* mismatches=0 ' cosim.log >/dev/null
          '';
          doInstallCargoArtifacts = false;
          installPhaseCommand = ''
            mkdir -p "$out"
            cp cosim.log "$out/"
            cp -R "$TMPDIR/cosim-out"/. "$out/"
            printf '%s\n' '${builtins.toJSON cosimConfig}' > "$out/accelerator-config.json"
            sha256sum ${rtl}/share/microblossom/rtl/${graphId}/MicroBlossomBus.v > "$out/rtl.sha256"
            verilator --version > "$out/verilator-version.txt"
            printf '%s\n' '{"rtl":"${rtl}","rtlSha256":"${manifest.rtlSha256}","scala":"${scala}","simulatorRev":"${simulatorRev}","fixture":"${fixture}","contract":"${contract}","correctionTable":"${correctionTable}","rtlManifestTiming":${builtins.toJSON manifest.timing},"syndromes":"${syndromes}"}' > "$out/identity.json"
          '';
          meta = {
            description = "R5 plain RTL co-simulation of Stim syndromes against the ${circuit} image RTL in Verilator";
            license = pkgs.lib.licenses.mit;
            platforms = [ system ];
          };
        };

      stimSyndromes = builtins.path {
        path = /. + builtins.getEnv "STIM_COSIM_CASES";
        name = "stim-cosim-cases.defects";
      };
    in
    {
      packages.${system} = {
        rtl-cosim-plain-d9-stim = mkCosim "d9" {
          src = mkSource true;
          scala = simulator.packages.${system}.microblossom-scala;
          simulatorRev = simulator.rev;
          syndromes = stimSyndromes;
        };
      };
    };
}
