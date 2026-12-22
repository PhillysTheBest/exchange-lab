# The venue: what stands around the engine

The matching engine decides who trades with whom. A real exchange needs a good deal more
around it before an order reaches the book and after an event leaves it: something that puts
many senders into one order, something that stops an obviously wrong order, a record that
lets the book be rebuilt after a crash, a second copy ready to take over, and a public feed
that tells the market what happened without saying who did it. `venue/` is that layer.

It is a teaching model of those stages, built so each one can be read in a single header and
checked by a test. It is not a production exchange, and it says where it falls short.

```
  session messages
        |
        v
  [ validate ] -> [ Sequencer ] -> [ journal ] -> [ Transition ]
   well formed      one order       on disk,       RiskGate -> MatchingEngine -> Publisher
   only             for everyone    before                                      |-> private reports
                    (preview)       anything                                    '-> public feed
                                    is applied
        a restart and a standby run the Transition on the journal's records, outputs muted
```

`venue/venue.hpp` joins the stages in that order around one engine. The risk gate sits after the
journal: a command the gate refuses is still a recorded command, so a restart gives the same
refusals. Everything in `venue/` is
header-only, allocates freely, does its file I/O off the engine's timed path, and uses the
engine through `process()` alone. **The engine gained no API for any of it**, so no pinned
hash or fingerprint moved.

## Try it

```bash
make test                         # includes test_venue, which checks every stage below
make test-net                     # the loopback demonstration: two clients, one venue, every step checked
make repl && build/release/repl < tools/repl_demo.txt   # the hand-driven book, ending with two amends and an auction
build/release/bench_matching_latency --stages           # the per-stage time stamps
```

In the app, `/book` is the same hand-driven book, so `amend ID PRICE QTY as OWNER` works there
too, and so do `auction SYM` and `uncross SYM`; type `help` inside it for the full list.

## The stages

### Sequencer: one order for everyone (`venue/sequencer.hpp`)

The engine takes requests from one caller, so on its own it never has to decide which of two
orders came first. A venue with many connections does, and the sequencer is the single place
where that is decided. Everything downstream (the risk gate, the journal, the engine, a
standby) sees one numbered stream and nothing else, which is why they can all agree.

- **Each session numbers its own messages from 1.** A repeated number is a resend and is
  dropped, so a client that retries after a timeout cannot enter the same order twice. A
  skipped number is refused, so the client knows to resend what was lost.
- **Fairness is round-robin.** Each pass takes at most one message from each session, and the
  session a pass starts with moves on each time, so no sender can starve another by sending
  faster. That is a stated rule, not a claim about arrival time.
- `MergeSequencer` is the threaded form: one lock-free ring per session (the engine's own
  `SpscRing`) and one thread putting them in line.

### Risk gate and kill switch (`venue/risk.hpp`)

The engine checks that an order is well formed. It does not ask whether the order is sane. The
gate asks that first, per member:

- **size and value:** one order may not exceed a quantity or a notional value;
- **price collar:** a limit price may not be too far from the last trade, and a market order
  becomes a limit order at the collar, so it cannot sweep the book to any price;
- **open orders:** a cap on how many orders one member may have resting;
- **throttle:** a cap on one member's messages per window, counted in venue messages rather
  than wall-clock time, so a replay of the journal makes the same decisions;
- **kill switch:** blocks a member and hands back a cancel for every order it has resting.

Cancels are never refused, because a member must always be able to get out. An amend is
checked like a new order at its new price and size. Everything in the gate is integer and
reads no clock.

### Journal, snapshot and crash recovery (`venue/journal.hpp`, `book_state.hpp`, `recovery.hpp`)

Because the engine gives the same output for the same input, it can be rebuilt after a crash
from its input alone. The journal is that input, written down: every request the engine was
given, numbered and checksummed, written before the engine sees it. An order that could not be
recorded is not allowed to trade.

- **A torn tail is dropped, never replayed.** A crash can leave half a record at the end of
  the file; the reader stops at the first record that is short or fails its checksum.
- **A snapshot is the book at rest.** The venue keeps its own list of resting orders, built
  from the event stream the way a strategy's book mirror is, because the engine exposes price
  levels and not the orders in them. Restoring sends those orders into a fresh engine in their
  original time order; a book at rest is never crossed, so nothing trades and every queue comes
  back as it was.
- **Recovery is restore, then replay.** The test cuts a run at an arbitrary request, recovers
  from the snapshot and the journal, finishes the run and compares the hash of the whole event
  stream with a run that was never interrupted. They match.
- **Read-only standby.** `venue/standby.hpp` follows a live writer's journal and applies each
  committed record through the same ordered path recovery uses (`apply_committed`, which runs
  `Transition::apply` with outputs muted). It is not a failover; see "The standby" below.

Where it falls short of a real venue: the journal flushes through the C library and does not
`fsync`, so it survives the process dying, not the machine losing power, and it is not
replicated to another machine before an order is acknowledged. The risk gate's own memory
(throttle counts, the kill list, the last trade price) is rebuilt by replay, because replay
runs the same `Transition::apply` as live traffic.

### Public feed and private reports, with gap recovery (`venue/feed.hpp`)

The engine emits one stream that names both sides of every trade. A venue never publishes
that. The publisher splits it in two:

- **private reports** go to one member each, about that member's own orders only. A fill says
  your order, the price and the size, and never who was on the other side;
- **the public feed** is anonymous and order by order, in the style of Nasdaq's ITCH: an order
  comes to rest, is executed, is deleted, or is reduced in place. Orders are named by a
  reference number the feed makes up, and the wire format has no field that could carry an
  owner.

The feed is numbered, so a listener that misses a message knows it. `FeedBook` is such a
listener: it rebuilds the book from the public feed alone, refuses a message that does not
follow the last, and catches up from a snapshot. The test drops messages on purpose and checks
the rebuilt book against the engine's own.

### Order amend (in the engine)

Amend is the one feature here that lives inside the engine, because only the engine knows an
order's place in its queue. Making an order smaller at the same price changes it in place and
**keeps its time priority**; changing its price or making it larger sends it to **the back of
the queue** under the same id, where it can trade like any new order. If the amended order
could not be given a place to rest, the request is refused whole and the order is left as it
was. The naive reference engine implements the same rule, and the differential fuzz test
compares the two with amends in the stream. Adding amend moved no pinned hash.

### Batch auction (in the engine, with operator controls in the venue)

A venue opens and sometimes reopens a market with an auction: orders are collected without
matching, so the book may cross, and then everything trades at one price. The engine supports
this per instrument.

- **Opening and closing.** `open_auction` stops matching for one instrument and `uncross`
  ends the auction. Each change of phase is reported as a `Phase` event, and the closing one
  carries the price the auction traded at (zero if nothing matched). Afterwards the instrument
  trades continuously again.
- **During an auction** only resting limit orders are taken. An IOC or market order, or opening
  or closing an auction out of turn, is refused with `WrongPhase`.
- **One price.** The price is the one that trades the most quantity; if several do, the one
  leaving the smaller imbalance; if several still tie, the lower price. The engine can report
  this indicative price and quantity at any time while the auction runs, and `uncross` in the
  hand-driven book prints it first.
- **One price for everyone.** Every fill is at that price, best price first and oldest first
  within a price. Self-trade prevention does not apply in an uncross: orders are matched as
  they stand.
- **Operator controls.** `Venue::open_auction` and `Venue::uncross` are the venue's own
  controls and go through the journal like any request. The risk gate refuses them from an
  ordinary session (`VenueOnly`).
- **On the public feed** an auction shows as `AuctionOpen`, then `AuctionClose` carrying the
  price, with each uncross trade as an `Exec` for the seller's resting order and a `Paired` for
  the buyer's, which together are one trade. `FeedBook` tracks whether an auction is running and
  the last uncross price.
- **Recovery.** The snapshot format (`PXSNAP02`) records which instruments are in an auction
  and restores them before their orders, so a snapshot taken mid-auction restores the same
  crossed book, and the journal replays to the same event hash.

Like amend, the naive reference engine implements the same rules and the differential fuzzer
compares them. The auction moved no pinned hash or fingerprint.

### Per-stage time stamps (`sim/pipeline.hpp`, `bench_matching_latency --stages`)

The engine's published measurement is service time: from taking an order off the inbound ring
to writing its last event. `--stages` adds a stamp when the gateway offers the order, so the
benchmark can also report how long each order waited for the matcher, and the two together.
That extra report is not part of the gate and is not service time. Stamping changes nothing
that is matched: the test checks the event hash with and without it.

### Instruments sharded across matcher threads (`venue/shards.hpp`)

One engine on one thread needs no locks because nothing is shared. To use more cores, a venue
runs several engines, gives each a fixed set of instruments, and puts a router in front.
Orders in different instruments never interact, so nothing has to be coordinated between
shards, and each shard has its own pools, so one busy instrument cannot use up the room
another needs.

What stays true: each shard's event stream depends only on the requests routed to it, so
thread timing cannot change it. The test checks every shard against a single-threaded run of
its own requests, and every instrument's final book against one unsharded engine's. What
changes: sequence numbers are per shard, so there is no longer one global order of events, as
on a real venue that publishes one feed channel per shard.

### Order-entry protocol and the loopback demonstration (`venue/wire.hpp`, `tools/netdemo.cpp`)

`venue/wire.hpp` is a small binary order-entry protocol in the style of an exchange's native
one (Nasdaq's OUCH is the well-known example): fixed little-endian fields and a length in front
of every message, because TCP delivers bytes, not messages. It does no I/O, and its frame
reader is tested by feeding it one byte at a time.

`tools/netdemo.cpp` is **the one program in the repository with a socket in it**, chosen on
2026-11-15 as a deliberate exception to the no-network rule. It is a demonstration, not an
experiment: it listens on the loopback address only, connects two clients from the same
process and checks each step of a short script (logon, an order and its fill, private reports
to both sides with no names attached, a resend dropped, a skipped number refused, a message
split in two, cancel on disconnect, and a reconnect that resumes where the session left off).
It exits 0 only if every step held, so `make test-net` is a test. It is not part of `make all`
or anything that produces evidence. It uses POSIX sockets; on Windows it says so and exits 0.

## Running it: modes, journal, retries, standby

`tools/venuectl.cpp` is the venue with no socket: commands on stdin or from a file, one line
each. Build it with `make venuectl`; the binary is `build/release/venuectl`.

| Mode | Command | Writes the journal | Restart guarantee | Emits reports |
|---|---|---|---|---|
| In memory | `venuectl --memory` | no | none | yes |
| Writer | `venuectl --journal J` | yes, holds an exclusive lock | process crash only | yes |
| Standby | `venuectl --follow J` | never | none; it is a copy, not a writer | never |
| Takeover | `venuectl --promote J` | yes, once it holds the lock | as the writer | yes, from the old writer's numbering |

`make test-venuectl` runs three scripts and exits 0 only if every step held:
`tools/venuectl_demo.sh` (restart, duplicate retry, damage, torn tail, storage faults, with real
processes), `tools/standby_demo.sh` (the follower against a live writer, 21 checks) and
`tools/takeover_demo.sh` (a standby becoming the writer, 12 checks).

**Journal compatibility.** The journal is format v2 (`PXJRNL02`): a 24-byte header, then
fixed 59-byte records, one per committed command, each checksummed, numbered from 1 with no
gaps. The header carries a fingerprint of the session count and risk limits, so a journal opens
only under the configuration it was written with. A v1 journal (`PXJRNL01`, the old
`JournalWriter`) is not read by the writer or the standby; they report `BadFormat` and leave the
file alone. Reading v1 is the explicit legacy class `JournalReader`, used by `DurableEngine`;
nothing converts v1 to v2.

**Retry semantics.** The sequencer numbers each session's messages, so a retry of a recorded
command is `duplicate` and never trades twice. A journal write has three outcomes:

- `storage-not-written`: nothing reached the file and no number was used. Retry the same message.
- `storage-UNCERTAIN`: the write may have left a complete record, an incomplete suffix or
  nothing. The venue halts. Reopen the journal (the writer repairs an incomplete suffix and
  replays a complete record), read what it reports, then retry. Do not retry blindly.
- applied: the command is recorded. That says nothing about business acceptance (a risk
  refusal is a recorded command) and nothing about a response having reached the client.

**The standby.** `venuectl --follow J` reads `J` without ever opening it for writing, taking the
writer's lock, repairing or truncating it, or emitting a historical report. Commands: `poll`
(read what is new and apply it) and `show`.

- *Boundary read.* A record is returned only when all 59 bytes are in the file, its checksum
  holds and its number is the next one. That is committed to the journal, not confirmed to the
  client: the writer appends before it applies and replies, so a standby can hold a command the
  writer never answered. Its state is journal-committed state, and `show` is not an
  acknowledgement.
- *Incomplete final record.* `poll` applies nothing from it, reports `waiting=1`, exits 0 and
  leaves the bytes unchanged. When the rest arrives the next `poll` applies it.
- *Corruption.* A bad checksum, number gap, wrong configuration or v1 header stops the standby
  with that status. The status is sticky, the file is untouched and `venuectl` exits 2.
- *Same decisions.* Applying records through `apply_committed` gives the same book, sequence
  positions, throttle windows and last trade prices as the writer
  (`test_standby_matches_writer`, and a clean-control comparison in `standby_demo.sh`).
- *Takeover.* See the next section. The standby reads the file only, so it is as far behind as
  the disk is, and a takeover is something you ask for, not something that happens by itself.

### Takeover: a standby becomes the writer

`venuectl --promote J` (in code, `promote(standby, engine, feed, report)` in `venue/venue.hpp`)
does three things in order:

1. The standby reads what the old writer has committed (a last `poll`). If the history is
   damaged it stops here and takes nothing over.
2. A new `Venue` opens the journal as the exclusive writer. **The lock is the fence.** If the old
   writer still holds it, the takeover is refused with `NotOwner` (exit 2), the file is not
   touched and the standby stays a standby. If the old writer is gone, an incomplete final
   record is cut off before anything is appended, exactly as on a restart (`RepairedTail`).
3. The new venue replays the whole journal into a fresh engine with every output muted, so report
   and feed numbers carry on where the old writer's committed history ends, and
   `Takeover::standby_in_seq` says what the standby had applied just before.

What it gives you: the new writer's book, sequence positions, risk memory and numbering equal
those of a venue that never stopped (`tools/takeover_demo.sh` compares them with a clean
control). A command the old writer journaled but never answered exists and is applied once; a
client that retries it gets `duplicate`.

What it does not give you:

- **No automatic failover.** Nothing detects that the writer died, picks a successor or points
  clients at it. A person or a supervisor runs the takeover.
- **No replication.** The journal is one local file. A takeover on another machine needs the
  file to be there, and nothing here copies it.
- **A replay as the cost.** The standby's own engine is not reused; the new writer replays the
  journal, which takes as long as a restart (about 0.2 s for 200,000 commands on the machine in
  `docs/ENGINE.md`; a measurement, not a promise).
- **The lock is only as good as the file system.** It is an operating-system lock on a local
  file (`flock`; `LockFileEx` on Windows). On a network file system its behaviour is the file
  system's, so do not rely on it there.

**Platform boundary.** The venue is header-only and builds with the rest of the project on Linux,
macOS and Windows (MSYS2). The single-writer lock is `flock` on Linux and macOS and `LockFileEx`
on Windows, on one byte far beyond the end of the file so a standby can still read the data.
`venuectl` uses no POSIX call. What differs by platform:

| Piece | Linux | macOS | Windows |
|---|---|---|---|
| Journal, venue, standby, takeover (library) | tested every push | tested every push | written, compiled by CI; run by `test_venue*` |
| `venuectl` and the three demo scripts (`make test-venuectl`) | tested every push | tested every push | run by CI in a step that is allowed to fail until its first result is read |
| `test_venue_crash`, `test_venue_throttle_restart` (real processes, signals, pipes) | run | run | print SKIP |
| `make test-net` (loopback sockets) | run | run | prints that it needs POSIX and exits 0 |

The Windows lock and the demo scripts were written without a Windows machine to run them on:
treat Windows as unverified for the journal until the CI step has gone green, and do not rely on
it for a journal you care about before then. Nothing here claims power-loss durability on any
platform.

## The arena through the venue (venue mode)

By default a simulated session hands each strategy request straight to `MatchingEngine::process()`,
the fast path every published number was made on. **Venue mode** sends each request as a
`Command` from that strategy's session through `Venue::submit()`, the same client submission
call the driver and the loopback demo use: validation, per-session sequencing (one client
sequence per strategy, from 1), the risk gate, then the shared transition and the engine. A
request the gate refuses never reaches the engine; the strategy sees a `Rejected` event whose
reason is `kRiskReasonBase` plus the `RiskReject`, and the session counts it in
`venue_risk_rejects`. The operator commands stay trusted and the simulated clock is untouched.
There is no journal in a simulation, so it has no restart guarantee, and replaying a journal
would not restore the scheduler or a strategy's random numbers.

Where you can turn it on:

| Where | How |
|---|---|
| The app, watching a market | `/watch venue`, `/watch venue-max-qty=50` (also `venue-max-open=N`, `venue-max-msgs=N`; any limit implies `venue`) |
| The app, exploring | `/sweep --venue`, with `--set=venue.max_order_qty=N` and the other `venue.*` fields as limits |
| The programs | `arena_lab --venue [--venue-max-qty=N ...]`, `sweep_lab --venue` |
| Code | `SessionConfig::venue_mode = true`, `venue_limits`, `venue_log_cap` in `arena/session.hpp` |

With no limit set, a venue-backed session has the same hash as the engine-only one on the same
seed (`tests/test_arena_venue.cpp` checks it on 30,000 requests). With a limit it is a different
market on purpose: the same strategies, a venue that refuses some of what they send.

`/compare` and `/reproduce` do not offer it. A suite fixes the session's settings so that two
runs are comparable (`docs/RUNNER.md`), and a suite file may not set `session.*`; a venue with
limits is a condition of the market, so a run on it would not be comparable with the others.

## What the tests check

`tests/test_venue.cpp` runs in `make test`. It covers the journal's round trip and its torn
tail; crash recovery against an uninterrupted run; that a snapshot is the book; a standby
taking over, and stopping on a lost record; the public feed and private reports, with messages
dropped on purpose; every risk check and the kill switch; the sequencer's resend, gap and
fairness rules; that stage stamps change nothing; shards against single-threaded runs; the
wire format byte by byte; amend and auctions through the whole venue, including a snapshot taken mid-auction.

## What it does not change

- **The engine's rules hold.** It stays single-threaded, allocates nothing after
  construction, and is called only through `process()`.
- **The arena is unchanged unless you ask.** Sessions, suites and every published result are
  produced exactly as before. `arena/session.hpp` can send its requests through the venue, but
  only when asked (next section); the default, `/compare` and every pinned hash never do.
- **One socket, on the loopback address, in one demonstration.** Every program that produces
  evidence still runs in one process with no network.
