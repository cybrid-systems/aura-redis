#!/usr/bin/env bash
# Pure-Aura engine (Lisp data plane) unit suites: store types + RESP codec.
# Requires .deps/aura built (AURA_BIN) or falls back to the dev container.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
export AURA_SANDBOX=off AURA_PIPELINE_STRICT=0
export AURA_PATH="${AURA_PATH:-$ROOT/.deps/aura/lib}"
AURA_BIN="${AURA_BIN:-$ROOT/.deps/aura/build/aura}"

# The store suite is the one that guards the typed store ops (SET / ZSET /
# LIST range). test_resp.aura and test_store_list.aura are the older suites;
# they run here too so one command covers the pure-Aura surface.
SUITES=(tests/test_store_types.aura tests/test_store_list.aura tests/test_resp.aura
         tests/test_store_parity.aura)

run_local() {
  local suite="$1"
  "$AURA_BIN" "$suite" 2>&1
}

run_docker() {
  local suite="$1"
  sudo docker run --rm -v "$ROOT:/work" -w /work \
    -e AURA_SANDBOX=off -e AURA_PIPELINE_STRICT=0 \
    -e AURA_PATH=/work/.deps/aura/lib \
    ghcr.io/cybrid-systems/dev:v1.0.7 \
    "/work/.deps/aura/build/aura" "$suite" 2>&1
}

for suite in "${SUITES[@]}"; do
  OUT=""
  if [[ -x "$AURA_BIN" ]] && "$AURA_BIN" -e '(display 1)' >/dev/null 2>&1; then
    OUT="$(run_local "$suite")" || true
  else
    echo "run-aura-engine-tests: host aura unavailable; using docker"
    OUT="$(run_docker "$suite")" || true
  fi
  printf '%s\n' "$OUT"
  # A suite that printed FAILED must fail the run, even though it also
  # printed "OK" for the checks that passed.
  if printf '%s' "$OUT" | grep -q 'FAILED'; then
    echo "run-aura-engine-tests: FAILED ($suite)" >&2
    exit 1
  fi
  # the older suites end with "<name>: OK", the newer ones with "ALL PASSED"
  if ! printf '%s' "$OUT" | grep -qE 'ALL PASSED|: OK'; then
    echo "run-aura-engine-tests: FAILED ($suite)" >&2
    exit 1
  fi
done
echo "run-aura-engine-tests: ALL PASSED"
