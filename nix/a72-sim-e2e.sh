# Run the A72 MicroBlossom binary against the RTL accelerator simulation.
#
# The A72 binary (optionally under an instruction-set emulator) reaches the
# simulated accelerator through the 32-bit MMIO socket bridge. Two sessions run:
#   1. the embedded accelerator contract test on the contract graph;
#   2. a decode of generated syndromes on the decode graph, compared against
#      the serial minimum-weight perfect matching reference.
#
# With an offloading accelerator the A72 completes the pairs the accelerator
# matched by itself from the decoding graph; the bridge records the pairs the
# simulated accelerator really matched (WORKDIR/decode.pre-matchings.jsonl) and
# the completed pairs must cover the same defects with the same weight.
#
# The decode session runs the accelerator configuration of the Coyote vFPGA
# build (MICROBLOSSOM_A72_* and the simulator settings below come from the
# same Nix attribute set) and reaches it through the same folded vFPGA user
# window, with the same A72 arguments as on the board. The decode output is
# reduced to one line per case (fusion-blossom's minimum weights for a valid
# matching) and must be byte-identical to fusion-blossom's expected file.
#
# Required environment (set by the Nix wrapper):
#   MICROBLOSSOM_A72_BIN          the A72 binary
#   MICROBLOSSOM_A72_RUNNER       emulator command prefix (may be empty)
#   MICROBLOSSOM_A72_CONTRACT_GRAPH, MICROBLOSSOM_A72_DECODE_GRAPH
#   JAVA, MICROBLOSSOM_SCALA_JAR  Scala/Verilator simulation runtime
#   MICROBLOSSOM_A72_WINDOW, MICROBLOSSOM_A72_WINDOW_BYTES, MICROBLOSSOM_A72_READOUT_BASE
#                                 vFPGA window the decode session uses
#   MICROBLOSSOM_A72_MAX_DEFECTS  largest syndrome the accelerator accepts (edge cases)
#   MICROBLOSSOM_A72_APP_RTL      accelerator RTL of the vFPGA build (optional parity check)
#   BUS_TYPE, USE_32_BUS, CLOCK_DIVIDE_BY, BROADCAST_DELAY, CONVERGECAST_DELAY,
#   CONTEXT_DEPTH, CONFLICT_CHANNELS, SUPPORT_LAYER_FUSION, SUPPORT_LOAD_STALL_EMULATOR
#                                 simulated accelerator configuration
#   MICROBLOSSOM_A72_MODEL_TIME   default CPU cost model READ_NS,WRITE_NS,CYCLE_NS (optional)
#
# With SUPPORT_LAYER_FUSION=1 the decode session passes the decode graph's
# layer table (--layers) to the A72 binary; --layer-fusion decodes with the
# rounds arriving one by one (MicroBlossom's layer fusion), which needs the
# load-stall emulator. --model-time runs the simulated accelerator on the
# modeled A72 timeline (r02 per-access costs), so the accelerator's timer, the
# round arrivals and the A72's own timestamps measure modeled time.

usage() {
  cat <<EOF
usage: microblossom-a72-sim-e2e [--cases N] [--seed S] [--error-rate P] [--workdir DIR]
                                [--decode-graph GRAPH.json] [--contract-graph GRAPH.json]
                                [--skip-contract] [--timeout SECONDS] [--repeat N]
                                [--cases-file CASES.defects] [--cycle-trace] [--corrections]
                                [--model-time READ_NS,WRITE_NS,CYCLE_NS | --no-model-time]
                                [--layer-fusion] [--decode-arg ARG]...
       microblossom-a72-sim-e2e --serve SOCKET [--workdir DIR] [--model-time ...]
         serve the simulated vFPGA accelerator (decode graph, vFPGA window) at
         SOCKET for one external A72 client, then exit with the bridge; the
         accelerator's own pre-matchings go to DIR/serve.pre-matchings.jsonl

  --cases-file   decode the given syndromes (embedded defects format) instead
                 of generated ones
  --cycle-trace  record the simulated accelerator cycles of every decode-session
                 access in WORKDIR/decode.cycles
  --corrections  write the correction edges and counters of every decoded case
                 to WORKDIR/corrections.jsonl
  --model-time   model the A72's time: READ_NS per read plus the bus transaction,
                 WRITE_NS per posted write, CYCLE_NS per accelerator cycle
                 (default \$MICROBLOSSOM_A72_MODEL_TIME); the A72 timer then runs
                 at 1/CYCLE_NS
  --layer-fusion decode with layer fusion (rounds arrive one by one)
  --decode-arg   extra argument for the A72 decode (e.g. --round-interval-ns 1000)
EOF
}

cases=200
seed=1
error_rate=0.05
workdir=""
session_timeout=1800
skip_contract=0
repeat=2
serve=""
cases_file=""
cycle_trace=0
write_corrections=0
model_time="${MICROBLOSSOM_A72_MODEL_TIME:-}"
layer_fusion=0
decode_extra=()
contract_graph="${MICROBLOSSOM_A72_CONTRACT_GRAPH:?}"
decode_graph="${MICROBLOSSOM_A72_DECODE_GRAPH:?}"
while [ $# -gt 0 ]; do
  case "$1" in
    --cases) cases="$2"; shift 2 ;;
    --seed) seed="$2"; shift 2 ;;
    --error-rate) error_rate="$2"; shift 2 ;;
    --workdir) workdir="$2"; shift 2 ;;
    --decode-graph) decode_graph="$2"; shift 2 ;;
    --contract-graph) contract_graph="$2"; shift 2 ;;
    --skip-contract) skip_contract=1; shift ;;
    --timeout) session_timeout="$2"; shift 2 ;;
    --repeat) repeat="$2"; shift 2 ;;
    --serve) serve="$2"; shift 2 ;;
    --cases-file) cases_file="$2"; shift 2 ;;
    --cycle-trace) cycle_trace=1; shift ;;
    --corrections) write_corrections=1; shift ;;
    --model-time) model_time="$2"; shift 2 ;;
    --no-model-time) model_time=""; shift ;;
    --layer-fusion) layer_fusion=1; shift ;;
    --decode-arg) decode_extra+=("$2"); shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
  esac
done

if [ -z "$workdir" ]; then
  workdir="$(mktemp -d "${TMPDIR:-/tmp}/microblossom-a72-sim.XXXXXX")"
fi
mkdir -p "$workdir"
workdir="$(cd "$workdir" && pwd)"
export MICROBLOSSOM_SIM_WORKDIR="$workdir/sim"
mkdir -p "$MICROBLOSSOM_SIM_WORKDIR"
export MICROBLOSSOM_JAVA_HEAP="${MICROBLOSSOM_JAVA_HEAP:-4G}"
# 32-bit AXI4-Lite accelerator bus: one bus transaction per 32-bit MMIO access
export BUS_TYPE="${BUS_TYPE:-AxiLite4}"
export USE_32_BUS="${USE_32_BUS:-1}"
unset USE_64_BUS
export CLOCK_DIVIDE_BY="${CLOCK_DIVIDE_BY:-2}"
window="${MICROBLOSSOM_A72_WINDOW:-direct}"
window_args=()
if [ "$window" != direct ]; then
  window_args=(--mmio-size "${MICROBLOSSOM_A72_WINDOW_BYTES:?}" --readout-base "${MICROBLOSSOM_A72_READOUT_BASE:?}")
fi
max_defects="${MICROBLOSSOM_A72_MAX_DEFECTS:-}"
export NO_WAVEFORM=1
export NO_DEBUGGER_FILES=1
model_args=()
timer_args=()
if [ -n "$model_time" ]; then
  model_args=(--model-time "$model_time")
  cycle_ns="${model_time##*,}"
  timer_args=(--timer-hz "$(awk -v c="$cycle_ns" 'BEGIN{printf "%.0f", 1e9 / c}')")
fi

if [ -n "$serve" ]; then
  echo "[a72-sim] serving the decode graph accelerator (window $window${model_time:+, modeled time $model_time}) at $serve"
  cd "$workdir"
  exec microblossom_a72_mmio_bridge "$decode_graph" "$serve" --window "$window" "${model_args[@]}" \
    --pre-matchings "$workdir/serve.pre-matchings.jsonl"
fi

read -r -a runner <<<"${MICROBLOSSOM_A72_RUNNER:-}"
echo "[a72-sim] workdir: $workdir"
echo "[a72-sim] binary: ${runner[*]:-(native)} $MICROBLOSSOM_A72_BIN"
file "$MICROBLOSSOM_A72_BIN" | sed 's/^/[a72-sim] /' || true

# run_session NAME GRAPH WINDOW BRIDGE_ARGS -- A72_ARGS...
run_session() {
  local name="$1" graph="$2" session_window="$3"
  shift 3
  local bridge_args=()
  while [ "$1" != -- ]; do
    bridge_args+=("$1")
    shift
  done
  shift
  # Unix socket paths are limited to 107 bytes, so the socket lives in a short temporary
  # directory rather than in a possibly deep workdir.
  local socket_dir
  socket_dir="$(mktemp -d "${TMPDIR:-/tmp}/mb-a72.XXXXXX")"
  local socket="$socket_dir/$name.sock"
  local bridge_log="$workdir/$name.bridge.log"
  local a72_log="$workdir/$name.a72.log"
  rm -f "$socket"
  (cd "$workdir" && exec microblossom_a72_mmio_bridge "$graph" "$socket" --window "$session_window" "${bridge_args[@]}") >"$bridge_log" 2>&1 &
  local bridge=$!
  local waited=0
  until grep -q '^A72_BRIDGE ready' "$bridge_log" 2>/dev/null; do
    if ! kill -0 "$bridge" 2>/dev/null; then
      cat "$bridge_log" >&2
      echo "[a72-sim] $name: bridge exited before becoming ready" >&2
      return 1
    fi
    if [ "$waited" -ge "$session_timeout" ]; then
      kill "$bridge" 2>/dev/null || true
      echo "[a72-sim] $name: bridge not ready after ${session_timeout}s" >&2
      return 1
    fi
    sleep 1
    waited=$((waited + 1))
  done
  echo "[a72-sim] $name: simulation ready after ${waited}s"
  local status=0
  timeout "$session_timeout" "${runner[@]}" "$MICROBLOSSOM_A72_BIN" \
    --mmio-socket "unix:$socket" "$@" >"$a72_log" 2>&1 || status=$?
  local bridge_status=0
  wait "$bridge" || bridge_status=$?
  if [ "$status" -ne 0 ] || [ "$bridge_status" -ne 0 ]; then
    tail -n 40 "$a72_log" >&2
    tail -n 40 "$bridge_log" >&2
    echo "[a72-sim] $name: A72 exit $status, bridge exit $bridge_status" >&2
    return 1
  fi
  rm -rf "$socket_dir"
  grep -h '^A72_BRIDGE reads=' "$bridge_log"
}

if [ "$skip_contract" -eq 0 ]; then
  run_session contract "$contract_graph" direct -- contract
  grep -h '^A72_CONTRACT ' "$workdir/contract.a72.log"
fi

edge_args=()
if [ -n "$max_defects" ]; then
  edge_args=(--edge-cases "$max_defects")
fi
if [ -n "$cases_file" ]; then
  cp "$cases_file" "$workdir/cases.defects"
else
  microblossom_a72_reference generate "$decode_graph" "$workdir/cases.defects" \
    --cases "$cases" --seed "$seed" --error-rate "$error_rate" "${edge_args[@]}"
fi
microblossom_a72_reference expected "$decode_graph" "$workdir/cases.defects" "$workdir/expected.txt"
decode_bridge_args=("${model_args[@]}" --pre-matchings "$workdir/decode.pre-matchings.jsonl")
if [ "$cycle_trace" -eq 1 ]; then
  decode_bridge_args+=(--cycle-trace "$workdir/decode.cycles")
fi
decode_args=("${timer_args[@]}" --graph "$decode_graph")
if [ "${SUPPORT_LAYER_FUSION:-0}" = 1 ]; then
  microblossom_a72_reference layers "$decode_graph" "$workdir/layers.txt"
  decode_args+=(--layers "$workdir/layers.txt")
fi
if [ "$layer_fusion" -eq 1 ]; then
  decode_args+=(--layer-fusion)
fi
decode_args+=("${decode_extra[@]}")
run_session decode "$decode_graph" "$window" "${decode_bridge_args[@]}" -- "${window_args[@]}" "${decode_args[@]}" --repeat "$repeat" decode "$workdir/cases.defects"
grep -h -e '^A72_HARDWARE ' -e '^A72_SUMMARY ' -e '^A72_LATENCY ' -e '^A72_LAYER_FUSION' "$workdir/decode.a72.log"
grep -h '^A72_BRIDGE_MODEL ' "$workdir/decode.bridge.log" || true
microblossom_a72_reference canonical "$decode_graph" "$workdir/cases.defects" \
  "$workdir/decode.a72.log" "$workdir/observed.txt"
if cmp "$workdir/expected.txt" "$workdir/observed.txt"; then
  echo "A72_EXPECTED_MATCH bytes=$(wc -c <"$workdir/expected.txt") sha256=$(sha256sum "$workdir/expected.txt" | cut -d' ' -f1)"
else
  diff "$workdir/expected.txt" "$workdir/observed.txt" | head -20 >&2
  echo "[a72-sim] decode results differ from fusion-blossom's expected file" >&2
  exit 1
fi

# The simulated accelerator must be the RTL the vFPGA build uses. SpinalHDL's
# simulation marks signals it exposes to the simulator; drop those markers.
# The vFPGA build carries the default decode graph, so another graph skips it.
if [ -n "${MICROBLOSSOM_A72_APP_RTL:-}" ] && [ "$decode_graph" = "$MICROBLOSSOM_A72_DECODE_GRAPH" ]; then
  sim_rtl="$(find "$workdir" -path '*rtl/MicroBlossomBus.v' -newer "$workdir/cases.defects" | sort | tail -n 1)"
  if [ -z "$sim_rtl" ]; then
    echo "[a72-sim] no simulated MicroBlossomBus.v found under $workdir" >&2
    exit 1
  fi
  normalize() { sed -e 's# /\* verilator public[a-z_]* \*/ \([;,]\)$#\1#' "$1"; }
  if diff <(normalize "$MICROBLOSSOM_A72_APP_RTL") <(normalize "$sim_rtl") >"$workdir/rtl-parity.diff"; then
    echo "A72_RTL_PARITY identical app_rtl_sha256=$(sha256sum "$MICROBLOSSOM_A72_APP_RTL" | cut -d' ' -f1) sim_rtl=$sim_rtl"
  else
    head -40 "$workdir/rtl-parity.diff" >&2
    echo "[a72-sim] simulated RTL differs from the vFPGA build's RTL ($(wc -l <"$workdir/rtl-parity.diff") diff lines)" >&2
    exit 1
  fi
fi

microblossom_a72_reference compare "$decode_graph" "$workdir/cases.defects" \
  "$workdir/decode.a72.log" | tee "$workdir/compare.log"

if grep -q '^A72_HARDWARE .* offloading=1' "$workdir/decode.a72.log"; then
  microblossom_a72_reference prematch "$decode_graph" "$workdir/cases.defects" \
    "$workdir/decode.a72.log" "$workdir/decode.pre-matchings.jsonl" | tee "$workdir/prematch.log"
fi

if [ "$write_corrections" -eq 1 ]; then
  microblossom_a72_reference corrections "$decode_graph" "$workdir/cases.defects" \
    "$workdir/decode.a72.log" "$workdir/corrections.jsonl"
fi
