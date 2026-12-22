#!/bin/sh
# tools/standby_demo.sh BIN — the read-only standby against a live writer, with real processes.
# BIN is a built venuectl. Exits 0 only if every step held. Uses a private temp dir. POSIX only.
B=$1; D=$(mktemp -d); trap 'kill $W 2>/dev/null; rm -rf "$D"' EXIT; J=$D/v.j; n=0; fails=0
ok() { n=$((n+1)); if [ "$1" = 0 ]; then echo "ok $n  $2"; else echo "FAIL $n  $2"; fails=$((fails+1)); fi; }
has() { grep -q -- "$1" "$D/out"; }
poll() { printf 'poll\nshow\n' | "$B" --follow "$1" >"$D/out" 2>"$D/err"; echo $?; }
LOAD='order 0 1 new 1 1 sell limit 100 140\norder 0 2 new 2 2 buy limit 100 10\norder 0 3 new 2 3 buy limit 100 5\n'

# The live writer is fed through an ordinary pipe, one step at a time: `step N` releases the
# file $D/N. Not a FIFO: a native Windows program cannot read an MSYS2 one.
feed() { for s in "$@"; do while [ -d "$D" ] && [ ! -e "$D/$s" ]; do sleep 0.1; done; cat "$D/$s" 2>/dev/null; done; }
step() { cat >"$D/$1.tmp"; mv "$D/$1.tmp" "$D/$1"; }

# 1. catch-up while the writer is alive and holds the file
feed s1 s2 end | "$B" --journal "$J" >"$D/wout" & W=$!
printf 'order 0 1 new 1 1 sell limit 100 140\norder 0 2 new 2 2 buy limit 100 10\n' | step s1
i=0; while [ $i -lt 50 ] && ! grep -q 'c2 applied' "$D/wout" 2>/dev/null; do sleep 0.1; i=$((i+1)); done
kill -0 $W 2>/dev/null; ok $? "writer process is still alive and holds the journal"
rc=$(poll "$J"); [ "$rc" = 0 ]; ok $? "follower exits 0 while the writer is live"
has 'poll: Ok applied=2 in_seq=2'; ok $? "follower caught up to the 2 committed commands"
has 'ask 100.0000 qty=130'; ok $? "follower shows 130 resting (10 filled once)"
printf 'order 0 3 new 2 3 buy limit 100 5\n' | step s2
i=0; while [ $i -lt 50 ] && ! grep -q 'c3 applied' "$D/wout" 2>/dev/null; do sleep 0.1; i=$((i+1)); done
printf 'poll\nshow\npoll\n' | "$B" --follow "$J" >"$D/out"
has 'poll: Ok applied=3 in_seq=3'; ok $? "a later poll sees the third command"
: | step end; wait $W; ok $? "writer exits normally (the follower never took its lock)"
FULL=$(wc -c <"$J")

# 2. incomplete final record: waits, bytes unchanged
cp "$J" "$D/t.j"; head -c $((FULL-20)) "$J" >"$D/t.j"; cp "$D/t.j" "$D/t.before"
printf 'poll\npoll\nshow\n' | "$B" --follow "$D/t.j" >"$D/out"; rc=$?
[ $rc = 0 ]; ok $? "incomplete tail: exit 0 (not an error)"
has 'poll: Ok applied=2 in_seq=2 .*waiting=1'; ok $? "incomplete tail: applied 2, waiting=1"
cmp -s "$D/t.j" "$D/t.before"; ok $? "incomplete tail: file bytes unchanged"
has 'ask 100.0000 qty=130'; ok $? "incomplete tail: no speculative fill from the partial record"

# 3. the rest arrives: one session keeps following across it (writer simulated by appending the bytes)
{ printf 'poll\n'; sleep 1; printf 'poll\nshow\n'; } | "$B" --follow "$D/t.j" >"$D/out" &
F=$!; sleep 0.3; tail -c 20 "$J" >>"$D/t.j"; wait $F
has 'poll: Ok applied=2 in_seq=2 .*waiting=1'; ok $? "before the rest: waiting"
has 'poll: Ok applied=3 in_seq=3 .*waiting=0'; ok $? "after the rest: resumed, 3 applied"
has 'ask 100.0000 qty=125'; ok $? "state equals the full journal (125 resting)"
cmp -s "$D/t.j" "$J"; ok $? "file now equals the writer's journal byte for byte"

# 4. clean control: same commands, one process, no follower
printf "$LOAD"'show\n' | "$B" --memory >"$D/ctl"
grep 'ask\|session' "$D/ctl" | sort >"$D/ctl.s"
printf 'poll\nshow\n' | "$B" --follow "$J" >"$D/out"; grep 'ask\|session' "$D/out" | sort >"$D/fol.s"
cmp -s "$D/ctl.s" "$D/fol.s"; ok $? "follower book and session positions equal a clean control"

# 5. interior corruption: reported, sticky, file untouched
cp "$J" "$D/bad.j"; printf '\377' | dd of="$D/bad.j" bs=1 seek=$((24+59+10)) conv=notrunc 2>/dev/null; cp "$D/bad.j" "$D/bad.before"
printf 'poll\npoll\n' | "$B" --follow "$D/bad.j" >"$D/out" 2>"$D/err"; rc=$?
[ $rc = 2 ]; ok $? "interior corruption: exit 2"
has 'poll: Corrupt applied=1'; ok $? "interior corruption: stops after the 1 good record"
grep -q 'Corrupt' "$D/err"; ok $? "interior corruption: reason printed"
cmp -s "$D/bad.j" "$D/bad.before"; ok $? "interior corruption: file bytes unchanged"

# 6. a v1 or foreign file is refused, never read as v2
printf 'PXJRNL01xxxxxxxxxxxxxxxxxxxxxxxxxxxx' >"$D/v1.j"
printf 'poll\n' | "$B" --follow "$D/v1.j" >"$D/out" 2>"$D/err"; rc=$?
[ $rc = 2 ]; ok $? "v1 journal: exit 2"
has 'BadFormat'; ok $? "v1 journal: BadFormat"
echo "$n checks, $fails failed"; [ $fails = 0 ]
