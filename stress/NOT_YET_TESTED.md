# What has not been stress tested enough

Written 2026-12-22, at commit 835e1b1. What has been done is in [README.md](README.md).

## Slow spots left alone

Measured on a shared 4-core virtual machine, so read the growth and not the exact numbers.

- **The kill switch checks every resting order.** Killing an owner with one order took 402 ms with 10,000,000 resting.
- **A client can pick order ids that collide.** One cancel-and-replace went from 0.09 µs to 26 µs with 10,000 ids.
- **Replaying the journal loads all of it.** 10,000,000 records took 3.3 s and needed a single 3.2 GB block of memory.
- **The price level list shifts.** Adding and cancelling an order at the worst of 10,000,000 price levels took 23 ms.

One more, seen by reading the code and not measured: a standby rereads the whole journal file every time it polls (`JournalFollower::read_more`), so polling gets slower as the file grows.

## Not stress tested at all

- **The app and the market simulator** (`app/`, `arena/`, `sim/`): the slash commands, venue mode, strategy install, comparisons, reports and the live viewer.
- **Data file import and replay.** It reads files from outside and has never been fuzzed.
- **Standby takeover under load.** Nothing polls or promotes a standby while a writer is busy.
- **The network programs** (`venuectl`, the loopback demo). The message reader is fuzzed, the socket handling is not.
- **The older journal format** (`JournalReader` and `JournalWriter`).

## Only partly stress tested

| Area | What was done | What is missing |
| --- | --- | --- |
| Fuzzing | minutes per run, a few million inputs, a tiny engine of 24 orders | runs of many hours, and larger books |
| Threads | up to 128 threads on 4 cores, short runs | long soak runs, and machines with many cores |
| Platforms | Linux x86-64 | Windows, macOS and ARM. ARM matters for the thread-to-thread queue, and Windows has its own journal lock |
| Disk failures | injected faults in the normal tests | a full or failing disk while under load |
| Process crashes | killed at two chosen points | killed at random moments under load |
| Benchmarks | engine, kill switch, replay from memory, message reader | orders through the venue with the journal on disk, snapshots, standby catch-up, more than one instrument |

## Not covered by any test

Power loss (the journal does not call `fsync`) and journals on a network drive.
