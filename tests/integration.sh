#!/bin/bash
set -eu
B="${1:-$(dirname "$0")/../build}"
FF="$B/ff"; FFD="$B/fsd"
S="${XDG_RUNTIME_DIR:-/tmp}/peekfs.sock"
P="${XDG_RUNTIME_DIR:-/tmp}/peekfs.pid"
OK=0; NG=0

cleanup() { pkill -f "$FFD" 2>/dev/null || true; sleep 1; rm -f "$S" "$P"; }
ok() { echo "  PASS $1"; OK=$((OK+1)); }
ng() { echo "  FAIL $1"; NG=$((NG+1)); }
wait_sock() { for i in $(seq 1 20); do [ -S "$S" ] && return 0; sleep 0.5; done; return 1; }

# ---- 1. full lifecycle -----------------------------------------------
echo "=== 1. lifecycle ==="
cleanup; "$FFD" >/dev/null 2>&1 &
wait_sock && ok "daemon starts" || ng "daemon start"
[ -n "$("$FF" cpp 2>/dev/null | head -1)" ] && ok "search works" || ng "search"
cleanup

# ---- 2. filters ------------------------------------------------------
echo "=== 2. filters ==="
cleanup; "$FFD" >/dev/null 2>&1 & wait_sock
"$FF" --type cpp main 2>/dev/null | grep -qP '^\d+ result' && ok "--type cpp" || ng "--type"
"$FF" --larger 1M --sort size:desc cpp 2>/dev/null | grep -qP '^\d+ result' && ok "--larger 1M" || ng "--larger"
"$FF" --sort time:desc cpp 2>/dev/null | grep -qP '^\d+ result' && ok "--sort time:desc" || ng "--sort"
cleanup

# ---- 3. standalone ---------------------------------------------------
echo "=== 3. standalone ==="
cleanup; TMP=$(mktemp -d)
echo x > "$TMP/hello.txt"; echo y > "$TMP/world.md"
"$FF" --only "$TMP" hello 2>/dev/null | grep -q hello && ok "standalone hello" || ng "standalone"
"$FF" --only "$TMP" --type md world 2>/dev/null | grep -q world && ok "standalone --type" || ng "standalone type"
rm -rf "$TMP"

# ---- 4. duplicate detection ------------------------------------------
echo "=== 4. dup detect ==="
cleanup; "$FFD" >/dev/null 2>&1 & wait_sock
"$FFD" >/dev/null 2>&1 && R=$? || R=$?
[ "$R" != 0 ] && ok "duplicate rejected" || ng "duplicate"
cleanup

# ---- 5. signal cleanup -----------------------------------------------
echo "=== 5. cleanup ==="
cleanup; "$FFD" >/dev/null 2>&1 & wait_sock
kill $(cat "$P" 2>/dev/null) 2>/dev/null; sleep 1
[ ! -S "$S" ] && ok "socket removed" || ng "socket"
[ ! -f "$P" ] && ok "pid removed" || ng "pid"
cleanup

# ---- 6. multi-keyword ------------------------------------------------
echo "=== 6. multi-kw ==="
cleanup; "$FFD" >/dev/null 2>&1 & wait_sock
"$FF" "cpp main" 2>/dev/null | grep -qP '^\d+ result' && ok "multi-kw cpp main" || ng "multi-kw"
cleanup

# ---- 7. update async -------------------------------------------------
echo "=== 7. update ==="
cleanup; "$FFD" >/dev/null 2>&1 & wait_sock
T0=$(date +%s%N); "$FF" --update >/dev/null 2>&1; T1=$(date +%s%N)
[ $(((T1-T0)/1000000)) -lt 1000 ] && ok "update <1s" || ng "update slow"
cleanup

# ---- 8. SORT in query doesn't break ----------------------------------
echo "=== 8. SORT-safe ==="
cleanup; "$FFD" >/dev/null 2>&1 & wait_sock
"$FF" SORT 2>/dev/null | grep -qP '^\d+ result' && ok "query=SORT works" || ng "query=SORT"
cleanup

echo ""
echo "=== $OK passed, $NG failed ==="
[ "$NG" -eq 0 ]
