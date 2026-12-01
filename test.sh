#!/usr/bin/env bash
set -uo pipefail
cd "$(dirname "$0")"
prefix="${XMEM_TEST_PREFIX:-${XMEM_TEST_PREFIX_DIR:-/tmp/xmem_kit_test_prefix}}"
mkdir -p "$prefix"
export WINEPREFIX="$prefix/wine" WINEDEBUG=-all WINEDLLOVERRIDES="winedbg.exe=d"
export XMEM_KIT_ARENA_MB="${XMEM_KIT_ARENA_MB:-64}"
if [ ! -f "$WINEPREFIX/system.reg" ]; then
  wineboot -i >/dev/null 2>&1
fi
start=$(date +%s.%N)
timeout "${XMEM_TEST_TIMEOUT:-300}" wine test/xmem_kit_test.exe
rc=$?
end=$(date +%s.%N)
echo "exit=$rc wall=$(echo "$end - $start" | bc)s"
exit "$rc"
