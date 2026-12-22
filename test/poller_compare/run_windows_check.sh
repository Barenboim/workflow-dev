#!/bin/bash
# Check the Windows poller for duplicate IOCP completions and crashes.
#
# Usage: run_windows_check.sh <build directory>
#
# The build directory must contain poller_compare.exe (unmodified
# src/kernel_win) and poller_compare_dupcheck.exe (built from the tree made
# by make_dupcheck.py). Results go to <build directory>/results.
#
# Environment:
#   WIN_RUN   command prefix that runs a Windows binary (empty on Windows,
#             for example wine64 on Linux)
#   REPEAT    runs of the cancel-heavy scenarios (default 10)

set -u
B=$(cd "$1" && pwd)
R=$B/results
WIN_RUN=${WIN_RUN:-}
REPEAT=${REPEAT:-10}
SCENARIOS="api lifecycle timers timer_delete read timeout write mod_del listen connect udp stop stress"
HEAVY="timeout mod_del stress stop lifecycle"
FAILED=0

rm -rf "$R"
mkdir -p "$R"
cd "$B"

runs_of()
{
	case " $HEAVY " in
	*" $1 "*) echo "$REPEAT" ;;
	*) echo 1 ;;
	esac
}

# $1: exe, $2: scenario, $3: run number; prints the exit code
run_one()
{
	local log="$R/$(basename "$1" .exe).$2.$3"

	WINEDEBUG=-all timeout 600 $WIN_RUN "./$1" "$2" > "$log.out" 2> "$log.err"
	echo $?
}

echo "== duplicate completion check (poller_compare_dupcheck.exe) =="
printf "%-14s %5s %11s %11s  %s\n" scenario runs duplicates incomplete "exit codes"
total_dup=0
total_inc=0
for s in $SCENARIOS; do
	n=$(runs_of "$s")
	codes=""
	dup=0
	inc=0
	for i in $(seq 1 "$n"); do
		codes="$codes $(run_one poller_compare_dupcheck.exe "$s" "$i")"
		f="$R/poller_compare_dupcheck.$s.$i.err"
		dup=$((dup + $(tr -d '\r' < "$f" | grep -c "DUPCHECK: duplicate")))
		inc=$((inc + $(tr -d '\r' < "$f" | grep -c "DUPCHECK: completion for an incomplete")))
	done

	printf "%-14s %5d %11d %11d %s\n" "$s" "$n" "$dup" "$inc" "$codes"
	total_dup=$((total_dup + dup))
	total_inc=$((total_inc + inc))
done

echo "total: $total_dup duplicate, $total_inc incomplete completions"
if [ "$total_dup" -ne 0 ] || [ "$total_inc" -ne 0 ]; then
	FAILED=1
	echo "first DUPCHECK lines:"
	cat "$R"/poller_compare_dupcheck.*.err | tr -d '\r' | grep "DUPCHECK" | head -20
fi

echo
echo "== crash check (poller_compare.exe, unmodified poller) =="
printf "%-14s %5s %8s  %s\n" scenario runs failures "exit codes"
total_fail=0
for s in $SCENARIOS; do
	n=$(runs_of "$s")
	codes=""
	fail=0
	for i in $(seq 1 "$n"); do
		c=$(run_one poller_compare.exe "$s" "$i")
		codes="$codes $c"
		if [ "$c" -ne 0 ]; then
			fail=$((fail + 1))
		fi
	done

	printf "%-14s %5d %8d %s\n" "$s" "$n" "$fail" "$codes"
	total_fail=$((total_fail + fail))
done

echo "total: $total_fail failed runs"
if [ "$total_fail" -ne 0 ]; then
	FAILED=1
fi

echo
echo "== full report (poller_compare.exe, all scenarios in one process) =="
WINEDEBUG=-all timeout 900 $WIN_RUN ./poller_compare.exe > "$R/report.raw" 2> "$R/report.log"
echo "exit code $?"
tr -d '\r' < "$R/report.raw" | grep -E '^[a-z_]+\.[a-z_0-9]+: ' > "$R/windows_report.txt"
cat "$R/windows_report.txt"
echo
echo "== details =="
tr -d '\r' < "$R/report.log"

exit $FAILED
