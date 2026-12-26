{
  # RTL co-simulation of Stim syndromes on the circuit-level d9 offloading image RTL.
  #
  # The same derivation as the session's d9 co-simulation (r5-pl-mover/rtl-cosim-offload, source
  # df5587b): the image revision's RTL (microblossom-circuit-level-d9-offloading-rtl, sha256 b4f4ad5a...),
  # its Scala simulator jar and Verilator. One change: stim-syndromes.patch (against df5587b's
  # rtl_cosim.rs) lets the harness decode the shots of a cases.defects file
  # (MICROBLOSSOM_R5_COSIM_SYNDROMES) after the golden corpus, each checked as the corpus is: RTL
  # corrections equal the syndrome, weight equals the serial minimum, pre-matching readouts equal the
  # recovered pairs. decodes.jsonl records corrections and operations (kind "stim").
  #
  # Impure input (the syndrome file, absolute path): STIM_COSIM_CASES=/abs/cases.defects
  #   STIM_COSIM_CASES=... nix build --impure path:DIR#rtl-cosim-d9-stim
  description = "R5 RTL co-simulation of Stim syndromes (circuit-level d9 offloading image RTL)";

  inputs = {
    microblossom.url = "git+file:///home/theo/.worktrees/microblossom/perf-r5-provider-pl-mover-offloading?ref=perf/r5-provider-pl-mover-offloading&rev=df5587b109a696c13b03be7925c457c38d127684";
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

      # the image revision's source (the one the session's d9 co-simulation builds from), with the
      # Stim syndrome input added to its co-simulation harness (rtl_cosim.rs)
      src = pkgs.runCommand "microblossom-stim-cosim-src" { nativeBuildInputs = [ pkgs.patch ]; } ''
        cp -R ${microblossom} $out
        chmod -R u+w $out
        patch -d $out -p1 < ${./stim-syndromes.patch}
      '';

      mkCosim =
        graph:
        {
          scala,
          simulatorRev,
          syndromes,
          cases,
          rate,
          seed,
        }:
        let
          circuit = "circuit-level-${graph}";
          graphId = "${circuit}-v1";
          rtl = mb."microblossom-${circuit}-offloading-rtl";
          fixture = mb."microblossom-${circuit}-graph";
          contract = mb."microblossom-${circuit}-offloading-r5-service-contract";
          verilator = mb.verilator-5_014;
          manifest = builtins.fromJSON (builtins.readFile "${rtl}/share/microblossom/rtl/${graphId}/rtl-manifest.json");
          cosimConfig = {
            broadcastDelay = manifest.timing.broadcastDelay;
            convergecastDelay = manifest.timing.convergecastDelay;
            maxGrowablePipelineLatency = manifest.timing.maxGrowablePipelineLatency;
            injectRegisters = manifest.timing.injectedRegisters;
            supportOffloading = manifest.timing.supportOffloading;
          };
        in
        r5CraneLib.mkCargoDerivation {
          pname = "microblossom-${circuit}-r5-rtl-cosim-stim";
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
          MICROBLOSSOM_SKIP_CBINDGEN = "1";
          RUSTFLAGS = "--remap-path-prefix=${src}=.";
          buildPhaseCargoCommand = "cargo test --profile release --locked --lib --features offloading --no-run";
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
            export MICROBLOSSOM_R5_COSIM_CASES=${toString cases}
            export MICROBLOSSOM_R5_COSIM_RATE=${rate}
            export MICROBLOSSOM_R5_COSIM_SEED=${toString seed}
            export MICROBLOSSOM_R5_COSIM_SYNDROMES=${syndromes}
            export MICROBLOSSOM_R5_COSIM_OUT="$TMPDIR/cosim-out"
            mkdir -p "$MICROBLOSSOM_SIM_WORKDIR"
            cargo test --profile release --locked --lib --features offloading rtl_cosim -- \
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
            printf '%s\n' '{"rtl":"${rtl}","rtlSha256":"${manifest.rtlSha256}","scala":"${scala}","simulatorRev":"${simulatorRev}","fixture":"${fixture}","contract":"${contract}","rtlManifestTiming":${builtins.toJSON manifest.timing},"syndromes":"${syndromes}"}' > "$out/identity.json"
          '';
          meta = {
            description = "R5 RTL co-simulation of Stim syndromes against the ${circuit} image RTL in Verilator";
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
        rtl-cosim-d9-stim = mkCosim "d9" {
          scala = mb.microblossom-scala;
          simulatorRev = microblossom.rev;
          syndromes = stimSyndromes;
          cases = 0;
          rate = "0.0";
          seed = 1;
        };
      };
    };
}
