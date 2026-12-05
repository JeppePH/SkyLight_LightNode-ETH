#!/usr/bin/env sh
# Builds and runs the PC-side unit tests of the pure web logic (src/jsonlite.h, src/httplite.h).
# Needs any g++ (e.g. MSYS2 ucrt64: C:/msys64/ucrt64/bin). Uses the address/UB sanitizers when the
# toolchain has them (Linux/macOS), and a plain build otherwise (MinGW).
set -e
cd "$(dirname "$0")/../.."
OUT="${TMPDIR:-${TEMP:-/tmp}}/web_logic_test"
SRC="tools/host_tests/web_logic_test.cpp"
if ! g++ -std=c++17 -Wall -Wextra -Wpedantic -fsanitize=address,undefined -g -I src "$SRC" -o "$OUT" 2>/dev/null; then
    echo "(sanitizers not available here - plain build)"
    g++ -std=c++17 -Wall -Wextra -Wpedantic -g -I src "$SRC" -o "$OUT"
fi
"$OUT"
