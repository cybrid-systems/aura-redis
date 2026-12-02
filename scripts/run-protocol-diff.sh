#!/usr/bin/env bash
# Differential RESP protocol check: the pure-Aura engine, the native C plane
# and (when available) a stock redis must answer every malformed and edge-case
# request with byte-identical replies.
#
# Usage: scripts/run-protocol-diff.sh [--no-redis]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

NATIVE_PORT="${AURA_REDIS_NATIVE_PORT:-7800}"
AURA_PORT="${AURA_REDIS_AURA_PORT:-7799}"
REDIS_PORT="${AURA_REDIS_REDIS_PORT:-7900}"
LOGDIR="$(mktemp -d)"
PIDS=()

cleanup() {
  for p in "${PIDS[@]:-}"; do
    kill "$p" 2>/dev/null || true
    wait "$p" 2>/dev/null || true
  done
  rm -rf "$LOGDIR"
}
trap cleanup EXIT

wait_for() {
  local port="$1" tries=100
  while (( tries-- > 0 )); do
    if (exec 3<>"/dev/tcp/127.0.0.1/${port}") 2>/dev/null; then
      exec 3<&- 3>&-
      return 0
    fi
    sleep 0.1
  done
  return 1
}

./scripts/build-native.sh

# The Aura runtime that hosts both engines.
AURA_BIN="${AURA_BIN:-$ROOT/.deps/aura/build/aura}"
if [[ ! -x "$AURA_BIN" ]]; then
  AURA_BIN="$(command -v aura || true)"
fi
if [[ -z "$AURA_BIN" || ! -x "$AURA_BIN" ]]; then
  echo "run-protocol-diff: no aura runtime found" >&2
  exit 1
fi

# The native C plane.
export AURA_SANDBOX=off
export AURA_PATH="${AURA_PATH:-$ROOT/.deps/aura/lib}"
export AURA_REDIS_ENGINE=ffi
export AURA_REDIS_CORE_SO="$ROOT/native/build/libaura_redis_core.so"
AURA_REDIS_PORT="$NATIVE_PORT" "$AURA_BIN" src/redis/server_ffi.aura >"$LOGDIR/ffi.log" 2>&1 &
PIDS+=($!)

# The pure-Aura engine.
AURA_REDIS_PORT="$AURA_PORT" "$AURA_BIN" src/redis/server.aura >"$LOGDIR/aura.log" 2>&1 &
PIDS+=($!)

wait_for "$NATIVE_PORT" || { echo "native plane did not start" >&2; cat "$LOGDIR/ffi.log" >&2; exit 1; }
wait_for "$AURA_PORT" || { echo "aura engine did not start" >&2; cat "$LOGDIR/aura.log" >&2; exit 1; }

PORTS="$NATIVE_PORT,$AURA_PORT"
if [[ "${1:-}" == "--no-redis" ]] || ! command -v redis-server >/dev/null 2>&1; then
  echo "run-protocol-diff: no stock redis; comparing the two aura-redis engines"
else
  redis-server --port "$REDIS_PORT" --bind 127.0.0.1 --save '' --appendonly no \
    >"$LOGDIR/redis.log" 2>&1 &
  PIDS+=($!)
  wait_for "$REDIS_PORT" || { echo "redis did not start" >&2; cat "$LOGDIR/redis.log" >&2; exit 1; }
  PORTS="$PORTS,$REDIS_PORT"
fi

python3 tests/test_protocol_diff.py --ports "$PORTS"
