#!/bin/bash
set -u

DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$DIR"

STRESS_SEC="${STRESS_SEC:-65}"
SKIP_BUILD="${SKIP_BUILD:-0}"
FAIL=0
DMESG_START_LINE=$(dmesg | wc -l)

cleanup() {
	exec 3<&- 2>/dev/null || true
	if lsmod | grep -q '^sbpipe '; then
		rmmod sbpipe 2>/dev/null || true
	fi
}
trap cleanup EXIT

if [ "$(id -u)" -ne 0 ]; then
	echo "[FAIL] Run as root (sudo ./run_tests.sh)"
	exit 1
fi

echo "=== Platform ==="
echo "Kernel: $(uname -r) | Arch: $(uname -m) | CPUs: $(nproc)"

if [ "$SKIP_BUILD" -eq 0 ]; then
	echo "=== Build ==="
	make clean >/dev/null || exit 1
	make || exit 1
	gcc -O2 -Wall -Wextra -Werror -pthread test.c -o test || exit 1
fi

if lsmod | grep -q '^sbpipe '; then
	rmmod sbpipe || exit 1
fi

echo "=== TC-01 (capacity=256) ==="
insmod sbpipe.ko capacity=256 || exit 1
sleep 0.2
./test tc01 || FAIL=1
rmmod sbpipe || exit 1

echo "=== TC-01..TC-13 (capacity=4096) ==="
insmod sbpipe.ko || exit 1
sleep 0.2
./test all "$STRESS_SEC" || FAIL=1

echo "=== TC-14: rmmod while open and after close ==="
if ! exec 3< /dev/sbpipe0 2>/dev/null; then
	echo "[FAIL] TC-14a: cannot open /dev/sbpipe0"
	FAIL=1
elif rmmod sbpipe 2>/dev/null; then
	echo "[FAIL] TC-14: rmmod succeeded while file still open"
	FAIL=1
else
	echo "[PASS] TC-14a: rmmod refused while device open"
fi
exec 3<&- 2>/dev/null || true
rmmod sbpipe || { echo "[FAIL] TC-14b: rmmod failed after closing all files"; FAIL=1; }
if [ -e /dev/sbpipe0 ] || [ -e /dev/sbpipe1 ] || lsmod | grep -q '^sbpipe '; then
	echo "[FAIL] TC-14b: leftover device node or module after rmmod"
	FAIL=1
else
	echo "[PASS] TC-14b: rmmod clean, no leftover devices"
fi

echo "=== TC-15: dmesg check ==="
DMESG_NEW=$(dmesg | tail -n +"$((DMESG_START_LINE + 1))")
if printf '%s\n' "$DMESG_NEW" | grep -qiE 'oops|BUG:|WARNING:|Call Trace|sleeping function called from invalid context|KCSAN'; then
	echo "[FAIL] TC-15: kernel error/warning found in dmesg:"
	printf '%s\n' "$DMESG_NEW"
	FAIL=1
else
	echo "[PASS] TC-15: dmesg clean (no oops, BUG, or WARNING)"
fi

if [ "$FAIL" -eq 0 ]; then
	echo "ALL TESTS PASSED"
	exit 0
else
	echo "SOME TESTS FAILED"
	exit 1
fi
