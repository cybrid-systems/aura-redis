#!/usr/bin/env bash
# Command-level parity sweep: the two aura-redis engines against a stock
# redis, byte for byte, over the same setup on every server.
#
# Usage: scripts/run-command-sweep.sh [--no-redis]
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
  # the probe goes through python: not every bash has /dev/tcp
  local port="$1" tries=100
  while (( tries-- > 0 )); do
    if python3 -c "
import socket, sys
s = socket.socket()
s.settimeout(1)
sys.exit(0 if s.connect_ex(('127.0.0.1', ${port})) == 0 else 1)
" 2>/dev/null; then
      return 0
    fi
    sleep 0.1
  done
  return 1
}

./scripts/build-native.sh

AURA_BIN="${AURA_BIN:-$ROOT/.deps/aura/build/aura}"
if [[ ! -x "$AURA_BIN" ]]; then
  AURA_BIN="$(command -v aura || true)"
fi
if [[ -z "$AURA_BIN" || ! -x "$AURA_BIN" ]]; then
  echo "run-command-sweep: no aura runtime found" >&2
  exit 1
fi

export AURA_SANDBOX=off
export AURA_PATH="${AURA_PATH:-$ROOT/.deps/aura/lib}"
export AURA_REDIS_ENGINE=ffi
export AURA_REDIS_CORE_SO="$ROOT/native/build/libaura_redis_core.so"
AURA_REDIS_PORT="$NATIVE_PORT" "$AURA_BIN" src/redis/server_ffi.aura >"$LOGDIR/ffi.log" 2>&1 &
PIDS+=($!)

AURA_REDIS_PORT="$AURA_PORT" "$AURA_BIN" src/redis/server.aura >"$LOGDIR/aura.log" 2>&1 &
PIDS+=($!)

wait_for "$NATIVE_PORT" || { echo "native plane did not start" >&2; cat "$LOGDIR/ffi.log" >&2; exit 1; }
wait_for "$AURA_PORT" || { echo "aura engine did not start" >&2; cat "$LOGDIR/aura.log" >&2; exit 1; }

export AURA_REDIS_NATIVE_PORT="$NATIVE_PORT"
export AURA_REDIS_AURA_PORT="$AURA_PORT"
export AURA_REDIS_REDIS_PORT="$REDIS_PORT"

if [[ "${1:-}" == "--no-redis" ]] || ! command -v redis-server >/dev/null 2>&1; then
  echo "run-command-sweep: no stock redis; comparing the two aura-redis engines"
  python3 tests/test_command_sweep.py --redis-port "$NATIVE_PORT"
else
  redis-server --port "$REDIS_PORT" --bind 127.0.0.1 --save '' --appendonly no \
    >"$LOGDIR/redis.log" 2>&1 &
  PIDS+=($!)
  wait_for "$REDIS_PORT" || { echo "redis did not start" >&2; cat "$LOGDIR/redis.log" >&2; exit 1; }
  python3 tests/test_command_sweep.py --redis-port "$REDIS_PORT"
fi

# the same servers, now with random arguments: the fixed cases do not cover
# every combination the commands accept
echo "run-command-sweep: the random command fuzzer"
python3 tests/test_command_fuzz.py --redis-port "$REDIS_PORT" --rounds "${AURA_FUZZ_ROUNDS:-300}"
