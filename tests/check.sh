#!/usr/bin/env bash
# check.sh <input.mcap> [mcap-repack options]: converts the file and runs `verify` on the output. `verify` compares the
# content, reads the output through its summary and runs `mcap doctor`. Does it with the given options, and again
# without runs (--run-bytes 0). Exit 0 only if everything agrees.
# Environment: MCAP_REPACK = the converter, VERIFY = bench's verify, MCAP = the official CLI (default: `mcap` on
# the PATH; the first two are by default the builds of this checkout), OUT_DIR = the folder for the temporary output.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repack=${MCAP_REPACK:-$here/../build/mcap-repack}
verify=${VERIFY:-$here/../bench/build/verify}
export MCAP_CLI=${MCAP:-mcap}  # for the doctor run of verify
for tool in "$repack" "$verify" "$MCAP_CLI"; do
  command -v "$tool" >/dev/null || { echo "FAIL: there is no program $tool"; exit 1; }
done
input=$1
shift
threshold=()
for ((i = 1; i < $#; i++)); do
  if [ "${!i}" = --large-threshold ]; then
    value=$((i + 1))
    threshold=(--large-threshold "${!value}")
  fi
done
tmp=$(mktemp -d "${OUT_DIR:-${TMPDIR:-/tmp}}/mcap-repack-check.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

echo "== $(basename "$input")"
check() {
  "$repack" "$input" "$tmp/out.mcap" "$@"
  "$verify" "$input" "$tmp/out.mcap" "${threshold[@]}" >"$tmp/verify" || { cat "$tmp/verify"; echo "FAIL: verify"; exit 1; }
  grep -q '^OK   doctor:' "$tmp/verify" || { echo "FAIL: mcap doctor did not run"; exit 1; }
  echo "OK: $(grep -c '^OK' "$tmp/verify") checks of verify, mcap doctor included (options: ${*:-none})"
}
check "$@"
check "$@" --run-bytes 0  # the last value of an option wins
