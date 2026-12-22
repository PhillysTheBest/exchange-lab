#!/bin/sh
# tools/bench_starts.sh BIN [ARGS] - CI's check that bench_matching_latency starts and finishes.
# The program exits 1 when a run misses its 2 us service-time gate. A shared runner cannot
# arbitrate that, so here the verdict is printed and not judged. What does not depend on the
# machine still fails: a crash, any other exit code, no verdict, or an allocation while matching.
o=$(mktemp); "$@" >"$o"; rc=$?
grep '^RESULT' "$o"; verdict=$?
grep -q 'allocations=0' "$o"; clean=$?
rm -f "$o"
[ $rc -le 1 ] && [ $verdict = 0 ] && [ $clean = 0 ] && exit 0
echo "bench_starts: exit $rc, verdict line $verdict, allocation-free $clean (0 is good)"; exit 1
