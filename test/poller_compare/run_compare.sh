#!/bin/bash
# Build poller_compare against the Unix poller (src/kernel) and the Windows
# poller (src/kernel_win), run both and diff the normalized reports.
#
# Usage: test/poller_compare/run_compare.sh [scenario ...]
#
# Environment:
#   OUT            output directory (default /tmp/poller_compare)
#   WIN_RUN        command that runs the Windows binary (default wine64);
#                  set to an empty string to only build it
#   WIN_REPORT     compare against an existing Windows report (for example
#                  stdout of poller_compare.exe captured on real Windows)
#   WIN_CC, WIN_CXX, WIN_SYSROOT
#                  MinGW-w64 compilers and OpenSSL prefix, see build_windows.sh

set -u
DIR=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$DIR/../.." && pwd)
OUT=${OUT:-/tmp/poller_compare}
WIN_RUN=${WIN_RUN-wine64}
WIN_REPORT=${WIN_REPORT:-}
REPORT_LINE='^[a-z_]+\.[a-z_0-9]+: '

mkdir -p "$OUT/linux" "$OUT/windows"

build_linux()
{
	local k=$ROOT/src/kernel
	local f

	for f in poller mpoller rbtree; do
		gcc -std=gnu90 -O2 -g -I"$k" -c "$k/$f.c" -o "$OUT/linux/$f.o" || return 1
	done

	g++ -std=c++11 -O2 -g -Wall -I"$k" -c "$DIR/poller_compare.cc" \
		-o "$OUT/linux/poller_compare.o" || return 1
	g++ -o "$OUT/poller_compare" "$OUT"/linux/*.o -lssl -lcrypto -lpthread
}

build_windows()
{
	"$DIR/build_windows.sh" "$OUT/poller_compare.exe"
}

echo "building Linux version..."
build_linux || exit 2
echo "building Windows version..."
build_windows || exit 2

echo "running Linux version..."
timeout 900 "$OUT/poller_compare" "$@" > "$OUT/linux.txt" 2> "$OUT/linux.log"
echo "  exit $? (details in $OUT/linux.log)"

if [ -n "$WIN_REPORT" ]; then
	tr -d '\r' < "$WIN_REPORT" | grep -E "$REPORT_LINE" > "$OUT/windows.txt"
elif [ -n "$WIN_RUN" ]; then
	echo "running Windows version with $WIN_RUN..."
	(cd "$OUT" && WINEDEBUG=-all timeout 900 $WIN_RUN ./poller_compare.exe "$@" \
		> windows.raw 2> windows.log)
	echo "  exit $? (details in $OUT/windows.log)"
	tr -d '\r' < "$OUT/windows.raw" | grep -E "$REPORT_LINE" > "$OUT/windows.txt"
else
	echo "Windows binary: $OUT/poller_compare.exe"
	exit 0
fi

if diff -u --label linux --label windows "$OUT/linux.txt" "$OUT/windows.txt"; then
	echo "reports are identical ($(wc -l < "$OUT/linux.txt") lines)"
else
	exit 1
fi
