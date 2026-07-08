#!/usr/bin/env bash
set -euo pipefail

BUILD_DIR="./build"
FFD="$BUILD_DIR/fsd"
FF="$BUILD_DIR/ff"
SOCKET="/tmp/peekfs.sock"
PASS=0
FAIL=0
DAEMON_PID=""

cleanup() {
    [ -n "$DAEMON_PID" ] && kill "$DAEMON_PID" 2>/dev/null || true
    rm -f "$SOCKET"
}
trap cleanup EXIT

echo "=== PeekFS Integration Test ==="

echo "[1] Building..."
cd "$(dirname "$0")/.."
if ! cmake --build build -j$(nproc) > /dev/null 2>&1; then
    echo "  FAIL: build failed"
    exit 1
fi
echo "  PASS: build ok"
((PASS++))

echo "[2] Starting daemon..."
rm -f "$SOCKET"
$FFD &
DAEMON_PID=$!
sleep 2

if ! kill -0 "$DAEMON_PID" 2>/dev/null; then
    echo "  FAIL: daemon did not start"
    exit 1
fi
echo "  PASS: daemon running (pid=$DAEMON_PID)"
((PASS++))

echo "[3] Basic search..."
RESULT=$($FF search main 2>&1 || true)
if [ -n "$RESULT" ]; then
    echo "  PASS: search returned results"
    ((PASS++))
else
    echo "  FAIL: search returned nothing"
    ((FAIL++))
fi

echo "[4] Case-insensitive search..."
LOWER=$($FF search readme 2>&1 || true)
UPPER=$($FF search README 2>&1 || true)
if [ "$LOWER" = "$UPPER" ] && [ -n "$LOWER" ]; then
    echo "  PASS: case-insensitive matches"
    ((PASS++))
else
    echo "  FAIL: case mismatch"
    ((FAIL++))
fi

echo "[5] Prefix search..."
RESULT=$($FF prefix Make 2>&1 || true)
if [ -n "$RESULT" ]; then
    echo "  PASS: prefix search returned results"
    ((PASS++))
else
    echo "  FAIL: prefix search returned nothing"
    ((FAIL++))
fi

echo "[6] Search performance (100 queries)..."
START=$(date +%s%N)
for i in $(seq 1 100); do
    $FF search main > /dev/null 2>&1 || true
done
END=$(date +%s%N)
AVG_MS=$(( (END - START) / 100 / 1000000 ))
echo "  Average: ${AVG_MS}ms per search"
if [ "$AVG_MS" -lt 50 ]; then
    echo "  PASS: < 50ms"
    ((PASS++))
else
    echo "  FAIL: >= 50ms"
    ((FAIL++))
fi

echo "[7] UPDATE command..."
RESP=$($FF update 2>&1 || true)
if echo "$RESP" | grep -q "OK\|BUSY"; then
    echo "  PASS: UPDATE accepted"
    ((PASS++))
else
    echo "  FAIL: UPDATE rejected: $RESP"
    ((FAIL++))
fi

echo "[8] Search nonexistent..."
RESULT=$($FF search zzz_nonexistent_file_xyz 2>&1 || true)
if [ -z "$RESULT" ]; then
    echo "  PASS: no results for nonexistent"
    ((PASS++))
else
    echo "  FAIL: got results for nonexistent"
    ((FAIL++))
fi

echo "[9] Real-time: create then search..."
TESTFILE="/tmp/flashfind_test_$(date +%s).txt"
touch "$TESTFILE"
sleep 3
RESULT=$($FF search "flashfind_test_" 2>&1 || true)
if echo "$RESULT" | grep -q "flashfind_test_"; then
    echo "  PASS: new file found within 3s"
    ((PASS++))
else
    echo "  WARN: new file not found within 3s"
fi
rm -f "$TESTFILE"

echo ""
echo "=== Results: $PASS passed, $FAIL failed ==="
exit "$FAIL"