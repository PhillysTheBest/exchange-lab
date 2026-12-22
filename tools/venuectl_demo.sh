#!/bin/sh
# tools/venuectl_demo.sh BIN — the restart guarantees, shown with real processes.
# BIN is a built venuectl. Exits 0 only if every step held. Uses a private temp dir.
B=$1; D=$(mktemp -d); trap 'rm -rf "$D"' EXIT; J=$D/v.j; n=0; fails=0
ok() { n=$((n+1)); if [ "$1" = 0 ]; then echo "ok $n  $2"; else echo "FAIL $n  $2"; fails=$((fails+1)); fi; }
has() { grep -q -- "$1" "$D/out"; }

# 1. a real process death (_exit, no cleanup) right after a trade
printf 'order 0 1 new 1 1 sell limit 100 140\norder 0 2 new 2 2 buy limit 100 10\ncrash\n' | "$B" --journal "$J" >"$D/out"; rc=$?
[ $rc = 137 ]; ok $? "process dies with status 137 after the trade"
# 2. restart: 130 left, session positions and sequence come from the journal
printf 'show\n' | "$B" --journal "$J" >"$D/out"
has 'replayed 2 commands'; ok $? "restart replays 2 committed commands"
has 'ask 100.0000 qty=130'; ok $? "130 still resting after restart (10 filled once)"
has 'session 0 next_client_seq=3'; ok $? "session 0 expects client seq 3"
# 3. retrying the committed order is a duplicate, the next number trades once
printf 'order 0 2 new 2 9 buy limit 100 10\norder 0 3 new 2 3 buy limit 100 5\nshow\n' | "$B" --journal "$J" >"$D/out"
has 'c2 duplicate'; ok $? "retry of committed seq 2 is a duplicate, no second fill"
has 'ask 100.0000 qty=125'; ok $? "next order trades once: 125 left"
# 4. restart again: same state, nothing resurrected
printf 'show\n' | "$B" --journal "$J" >"$D/out"
has 'ask 100.0000 qty=125'; ok $? "second restart still 125"
# 5. interior damage: refused, exit 2, file untouched
cp "$J" "$D/damaged"; sz=$(wc -c <"$D/damaged"); printf '\377' | dd of="$D/damaged" bs=1 seek=$((sz/2)) conv=notrunc 2>/dev/null
cp "$D/damaged" "$D/before"
printf 'show\n' | "$B" --journal "$D/damaged" >"$D/out" 2>"$D/err"; rc=$?
[ $rc = 2 ]; ok $? "interior damage: exit 2"
grep -q 'refused' "$D/err"; ok $? "interior damage: reason printed"
cmp -s "$D/damaged" "$D/before"; ok $? "interior damage: file bytes unchanged"
# 6. torn tail repaired, later appends survive a restart
cp "$J" "$D/torn"; sz=$(wc -c <"$D/torn"); head -c $((sz-7)) "$D/torn" >"$D/t2"
printf 'order 0 3 new 2 3 buy limit 100 5\n' | "$B" --journal "$D/t2" >"$D/out"
has 'RepairedTail'; ok $? "torn tail is repaired at open"
printf 'show\n' | "$B" --journal "$D/t2" >"$D/out"
has 'ask 100.0000 qty=125'; ok $? "append after repair survives the next restart"
# 7. storage failure: nothing consumed, same number retries, executes once
printf 'fault nowrite\norder 0 4 new 1 4 sell limit 101 7\norder 0 4 new 1 4 sell limit 101 7\nshow\n' | "$B" --journal "$J" >"$D/out"
has 'c4 storage-not-written'; ok $? "failed append reported as storage-not-written"
has 'c4 applied'; ok $? "same client seq retried and applied"
grep -c 'ask 101.0000 qty=7' "$D/out" | grep -q '^1$'; ok $? "order rests exactly once"
# 8. uncertain write: venue halts; reopening resolves it
printf 'fault short\norder 0 5 new 1 5 sell limit 102 3\norder 0 6 new 1 6 sell limit 102 3\n' | "$B" --journal "$J" >"$D/out"
has 'storage-UNCERTAIN'; ok $? "short write reported as uncertain"
has 'c6 halted'; ok $? "venue halted until reopened"
printf 'show\n' | "$B" --journal "$J" >"$D/out"
has 'RepairedTail'; ok $? "reopen cuts the incomplete record"
has 'next_client_seq=5'; ok $? "client seq 5 not committed: retry allowed"
# 9. refusing, not falling back
"$B" --journal /nonexistent-dir/v.j </dev/null >/dev/null 2>"$D/err"; rc=$?
[ $rc = 2 ]; ok $? "unusable journal path: exit 2, no memory fallback"
"$B" --journal "$J" --max-qty 5 </dev/null >/dev/null 2>"$D/err"; rc=$?
[ $rc = 2 ] && grep -q ConfigMismatch "$D/err"; ok $? "different limits on an existing journal: refused (ConfigMismatch)"
printf 'order 0 1 new 1 1 sell limit 100 5\nshow\n' | "$B" --memory >"$D/out"
has 'no restart guarantee'; ok $? "memory mode says it has no restart guarantee"
echo "$((n-fails))/$n steps passed"; [ $fails = 0 ]
