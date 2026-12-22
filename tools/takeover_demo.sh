#!/bin/sh
# tools/takeover_demo.sh BIN — a standby takes over from the writer, with real processes.
# BIN is a built venuectl. Exits 0 only if every step held. Uses a private temp dir. Needs a
# POSIX shell (on Windows, MSYS2's); see docs/PLATFORMS.md.
B=$1; D=$(mktemp -d); trap 'kill $W 2>/dev/null; kill $P 2>/dev/null; rm -rf "$D"' EXIT; J=$D/v.j; n=0; fails=0
ok() { n=$((n+1)); if [ "$1" = 0 ]; then echo "ok $n  $2"; else echo "FAIL $n  $2"; fails=$((fails+1)); fi; }
has() { grep -q -- "$1" "$D/out"; }

# The live writer is fed through an ordinary pipe, one step at a time: `step N` releases the
# file $D/N. Not a FIFO: a native Windows program cannot read an MSYS2 one.
feed() { for s in "$@"; do while [ -d "$D" ] && [ ! -e "$D/$s" ]; do sleep 0.1; done; cat "$D/$s" 2>/dev/null; done; }
step() { cat >"$D/$1.tmp"; mv "$D/$1.tmp" "$D/$1"; }

# 1. a live writer holds the journal; a takeover is refused and changes nothing
feed s1 s2 end | "$B" --journal "$J" >"$D/wout" & W=$!
printf 'order 0 1 new 1 1 sell limit 100 140\norder 0 2 new 2 2 buy limit 100 10\n' | step s1
i=0; while [ $i -lt 50 ] && ! grep -q 'c2 applied' "$D/wout" 2>/dev/null; do sleep 0.1; i=$((i+1)); done
cp "$J" "$D/before"
printf 'show\n' | "$B" --promote "$J" >"$D/out" 2>"$D/err"; rc=$?
[ $rc = 2 ]; ok $? "takeover while the old writer is alive: exit 2"
grep -q 'old writer still holds' "$D/err"; ok $? "takeover refused: reason printed (the lock is the fence)"
cmp -s "$J" "$D/before"; ok $? "takeover refused: journal bytes unchanged"

# 2. the writer dies mid-record; the standby takes over
printf 'order 0 3 new 2 3 buy limit 100 5\n' | step s2
i=0; while [ $i -lt 50 ] && ! grep -q 'c3 applied' "$D/wout" 2>/dev/null; do sleep 0.1; i=$((i+1)); done
kill -9 $W; : | step end; wait $W 2>/dev/null
FULL=$(wc -c <"$J"); head -c $((FULL-20)) "$J" >"$D/t.j"; cp "$D/t.j" "$J"   # the third record is torn
printf 'order 0 3 new 2 3 buy limit 100 5\norder 0 4 new 1 4 sell limit 101 20\nshow\n' | "$B" --promote "$J" >"$D/out" 2>"$D/err"; rc=$?
[ $rc = 0 ]; ok $? "takeover after the writer died: exit 0"
has 'promoted .*standby had applied 2, took over at in_seq 3'; ok $? "standby had applied the 2 committed commands, took over at 3"
has '1: order s0 c3 applied'; ok $? "the command the dead writer never finished is applied once now"
has '2: order s0 c4 applied'; ok $? "the next command is accepted"

# 3. same commands, one process, no takeover: identical book and positions
printf 'order 0 1 new 1 1 sell limit 100 140\norder 0 2 new 2 2 buy limit 100 10\norder 0 3 new 2 3 buy limit 100 5\norder 0 4 new 1 4 sell limit 101 20\nshow\n' | "$B" --memory >"$D/ctl"
grep 'ask\|bid\|session\|show' "$D/ctl" | sed 's/^[0-9]*: //' | sort >"$D/ctl.s"; grep 'ask\|bid\|session\|show' "$D/out" | sed 's/^[0-9]*: //' | sort >"$D/new.s"
cmp -s "$D/ctl.s" "$D/new.s"; ok $? "state after takeover equals an uninterrupted control"

# 4. a retry of a command the old writer had already recorded is a duplicate, not a second fill
printf 'order 0 2 new 2 2 buy limit 100 10\nshow\n' | "$B" --journal "$J" >"$D/out" 2>"$D/err"
has 'c2 duplicate'; ok $? "retry of a recorded command after takeover: duplicate"

# 5. the new writer is the one that holds the file now
feed end2 | "$B" --journal "$J" >"$D/w2" & P=$!
i=0; while [ $i -lt 50 ] && ! grep -q '^open ' "$D/w2" 2>/dev/null; do sleep 0.1; i=$((i+1)); done
printf 'show\n' | "$B" --promote "$J" >"$D/out" 2>"$D/err"; rc=$?
[ $rc = 2 ]; ok $? "a second takeover while the new writer runs: exit 2"
: | step end2; wait $P 2>/dev/null

# 6. damaged history: no takeover
cp "$J" "$D/bad.j"; printf '\377' | dd of="$D/bad.j" bs=1 seek=$((24+59+10)) conv=notrunc 2>/dev/null; cp "$D/bad.j" "$D/bad.before"
printf 'show\n' | "$B" --promote "$D/bad.j" >"$D/out" 2>"$D/err"; rc=$?
[ $rc = 2 ]; ok $? "interior corruption: no takeover, exit 2"
cmp -s "$D/bad.j" "$D/bad.before"; ok $? "interior corruption: file bytes unchanged"

echo "$n checks, $fails failed"
[ "$fails" = 0 ]
