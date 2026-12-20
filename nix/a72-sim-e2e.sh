# Run the A72 MicroBlossom binary against the RTL accelerator simulation.
#
# The A72 binary (optionally under an instruction-set emulator) reaches the
# simulated accelerator through the 32-bit MMIO socket bridge. Two sessions run:
#   1. the embedded accelerator contract test on the contract graph;
#   2. a decode of generated syndromes on the decode graph, compared against
#      the serial minimum-weight perfect matching reference.
#
# Required environment (set by the Nix wrapper):
#   MICROBLOSSOM_A72_BIN          the A72 binary
#   MICROBLOSSOM_A72_RUNNER       emulator command prefix (may be empty)
#   MICROBLOSSOM_A72_CONTRACT_GRAPH, MICROBLOSSOM_A72_DECODE_GRAPH
#   JAVA, MICROBLOSSOM_SCALA_JAR  Scala/Verilator simulation runtime

usage() {
  cat <<EOF
usage: microblossom-a72-sim-e2e [--cases N] [--seed S] [--error-rate P] [--workdir DIR]
                                [--decode-graph GRAPH.json] [--contract-graph GRAPH.json]
                                [--skip-contract] [--timeout SECONDS]
EOF
}

cases=200
seed=1
error_rate=0.05
workdir=""
session_timeout=1800
skip_contract=0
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
export BUS_TYPE=AxiLite4
export USE_32_BUS=1
unset USE_64_BUS
export CLOCK_DIVIDE_BY="${CLOCK_DIVIDE_BY:-2}"
export NO_WAVEFORM=1
export NO_DEBUGGER_FILES=1

read -r -a runner <<<"${MICROBLOSSOM_A72_RUNNER:-}"
echo "[a72-sim] workdir: $workdir"
echo "[a72-sim] binary: ${runner[*]:-(native)} $MICROBLOSSOM_A72_BIN"
file "$MICROBLOSSOM_A72_BIN" | sed 's/^/[a72-sim] /' || true

# run_session NAME GRAPH A72_ARGS...
run_session() {
  local name="$1" graph="$2"
  shift 2
  local socket="$workdir/$name.sock"
  local bridge_log="$workdir/$name.bridge.log"
  local a72_log="$workdir/$name.a72.log"
  rm -f "$socket"
  (cd "$workdir" && exec microblossom_a72_mmio_bridge "$graph" "$socket") >"$bridge_log" 2>&1 &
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
  grep -h '^A72_BRIDGE reads=' "$bridge_log"
}

if [ "$skip_contract" -eq 0 ]; then
  run_session contract "$contract_graph" contract
  grep -h '^A72_CONTRACT ' "$workdir/contract.a72.log"
fi

microblossom_a72_reference generate "$decode_graph" "$workdir/cases.defects" \
  --cases "$cases" --seed "$seed" --error-rate "$error_rate"
run_session decode "$decode_graph" decode "$workdir/cases.defects"
grep -h '^A72_SUMMARY ' "$workdir/decode.a72.log"
microblossom_a72_reference compare "$decode_graph" "$workdir/cases.defects" \
  "$workdir/decode.a72.log" | tee "$workdir/compare.log"
