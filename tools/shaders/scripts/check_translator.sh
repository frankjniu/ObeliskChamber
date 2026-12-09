#!/usr/bin/env bash
# Translator check: builds the harness, runs --warp-tests (its own SPIR-V checks; their outputs are also hashed by the
# self-tests' warp group), --self-tests (synthetic Ampere programs under 7 option sets against
# harness/selftests_expected.tsv) and --self-tests --fmz-check (the off-by-default --fmz changes exactly the programs with an
# FMZ instruction). Exit 0 only when the build succeeds and every check passes.
# Usage: tools/shaders/scripts/check_translator.sh [out dir] [--no-build]   (out dir default: a new temporary folder)
set -euo pipefail
SHADERS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT=""; BUILD=1
for a in "$@"; do
    case "$a" in
        --no-build) BUILD=0 ;;
        *) OUT="$a" ;;
    esac
done
[ -n "$OUT" ] || OUT="$(mktemp -d "${TMPDIR:-/tmp}/check_translator.XXXXXX")"
BIN="$SHADERS/build/bin/Release/net10.0"
if [ "$BUILD" = 1 ]; then
    log="$OUT/build.log"; mkdir -p "$OUT"
    if ! dotnet build "$SHADERS/harness/SpirvHarness.csproj" -c Release -o "$BIN" > "$log" 2>&1; then
        grep -E " error " "$log" | sort -u | head -20 || true
        echo "check_translator: build FAILED (log: $log)"; exit 1
    fi
    echo "build: ok"
fi
H="$BIN/spirv_harness.dll"
fail=0
dotnet "$H" --warp-tests "$OUT/warp" || { echo "warp-tests: FAILED"; fail=1; }
dotnet "$H" --self-tests "$OUT/self" --expected "$SHADERS/harness/selftests_expected.tsv" || { echo "self-tests: FAILED"; fail=1; }
dotnet "$H" --self-tests "$OUT/fmz" --fmz-check || { echo "fmz-check: FAILED"; fail=1; }
if [ "$fail" = 0 ]; then echo "check_translator: PASS (outputs in $OUT)"; else echo "check_translator: FAIL (outputs in $OUT)"; fi
exit $fail
