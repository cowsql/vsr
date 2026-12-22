# Durable kv under Jepsen: kill the whole group

## What it is for

`examples/kv` runs `VSR_REPLICATED`. A restarted server recovers from the other
two, so at most one server may be without its state at a time, and killing all
three loses the group by contract, even with every log intact.

`VSR_DURABLE` is the other mode. A server keeps its promises on its own disk
and comes back from it without asking anyone (docs/protocol.md "Restart and
persistence": a durable member whose record is NORMAL, VIEW_CHANGE or
TRANSITIONING restores that state from its own store). So the whole group may
crash at once and must come back with every answered write. That path, boot
restore, has never run on real processes.

This goal lets kv run in either mode, and runs the kill fault in durable mode
with whole-group kills.

## Settled

- `VSR_REPLICATED` stays kv's default, and every existing run stays as it is.
- Durable runs are fault runs: nightly, by hand, and on pull requests that touch
  `examples/`, `tests/jepsen/` or a Jepsen workflow.
- A kill keeps the page cache and the disk, so this doesn't test what a power
  cut loses. That is the next step ("After this").
- A library defect found here isn't fixed here. See "If a run finds a defect".

## The rules that shape the test

- **What a durable restart keeps.** A durable server killed with its log intact
  keeps its state while down, and restores it from its own store. Any number of
  such servers may be down at once.
- **What it may not do.** A durable restart over an intact log never runs a
  quorum recovery, unless its store still owes one, for example from an
  emptied restart that was killed before it recovered. So a kept restart whose
  previous start reached NORMAL must never report `recovering`. If it does,
  it took the replicated path, and the test fails.
- **A lost disk is still a lost disk.** A durable server restarted over an
  emptied directory owes a quorum recovery, as in replicated mode, and counts
  against `f` until it completes. So at most one server may be without its log
  at a time. While it recovers, the other two may still be killed with their
  logs: that is safe in durable mode, though it delays the recovery.
- **One mode per group.** A store records its durability, and a start in the
  other mode fails with `VSR_FAILURE_IDENTITY` (docs/protocol.md). A run picks
  one mode for all its starts.

## Parts

### 1. kv takes a durability mode

`kv serve` and `kv recover` take `--durable`, before their other arguments.
Without it, nothing changes. With it, the replica runs `VSR_DURABLE`. kv
already writes with `O_DIRECT` and `VSR_IO_SYNC_FDATASYNC`, so the store needs
no other option.

A start in the wrong mode for its store exits 1 with a message that names the
mode, not a bare "identity". `examples/README.md` says what each mode survives:
replicated, one server without its state at a time; durable, the whole group
crashing at once, with at most one disk lost at a time. It also says that a
group keeps its mode for good.

`kv-loopback` gets one durable scene: start a durable group, append, kill all
three with SIGKILL, recover all three with their logs, and read back every
append. Then one `kv recover` without `--durable` over a durable log must exit 1
with the mode message. This runs on every pull request, since the fault-free
job runs `kv-loopback`.

### 2. The Jepsen test takes the mode

A new option, `--durability replicated|durable`, defaults to `replicated`. The
run's servers all start in that mode, and the run's records say which.

In durable mode the `kill` fault (`tests/jepsen/src/vsr/kv/kill.clj`) also
kills groups:

- Besides one server, a kill may take two or all three at once, each with
  SIGKILL. In a 60 s run, at least one kill must take all three.
- Restarts over a kept log need no gate. A restart over an emptied directory
  keeps today's rule: only when the other two have their logs and have reached
  NORMAL since their last start. A run alternates kept and emptied restarts as
  today, but a whole-group kill restarts every server over its log.
- Restarts after a whole-group kill come in random order and at random times, so
  the group also restarts while some servers are still down.
- The final repairs start whatever is down, as today.

In replicated mode nothing in the kill fault changes.

### 3. The check

`:elle`, `:outcomes`, `:servers`, `:recovery` and `:rejoined` stay as they are,
in both modes. After a whole-group kill, Elle is what shows a lost write.

`:kills` becomes mode-aware:

- In durable mode, it refuses a kept restart whose previous start reached
  NORMAL and which then reports `recovering`.
- An emptied restart must still go through `recovering` before NORMAL, in both
  modes.
- A durable `kill` run alone needs at least one whole-group kill and one
  restart of each kind. One that killed too little must not pass as proof.
- Nothing else changes: no restart may set a log aside, and in replicated mode
  the rule of one server without its state stays.

`lein test` gets a written record for each new refusal: a durable kept restart
that recovers by quorum, an emptied restart that skips recovering, a durable
run without a whole-group kill, and a whole-group kill in replicated mode, which
the replicated controller must never do.

### 4. CI

`jepsen-faults.yml` gets a second job, beside today's, that runs the durable
plan: `kill`, then `partition,pause,kill`, 60 s each, strict. A second job runs
in parallel, so today's job stays at about 7 minutes and the new one takes
about 4 of its 20. The run list gains the mode, and `run-ci` and `run-ci-test`
validate it as they do the faults. `ci-report.clj` prints, for each
whole-group kill, the time until the group answered again and each server's
time from start to NORMAL.

## What to measure and report

- After each whole-group kill: the time from the last start to the first `:ok`,
  and each server's start to NORMAL, with the committed count.
- Throughput in durable mode against replicated mode, in `:ok` per second of the
  fault-free part of a run. Durable mode waits for `fdatasync`, so it may be
  slower. Report it; don't tune it away.

## What doesn't change

- Nothing under `src/` or `include/`.
- `make`, `make check` and `ci.yml` still don't build `examples/kv`.
- Every existing run, in replicated mode, with the same load and verdict.
- `tests/jepsen/cluster`.

## If a run finds a defect

The goal doesn't fix it in the library. It lands the test, writes the defect as
an open problem in `docs/design/open/`, marks that run with the record's name,
and says so first in its result. A defect in `examples/` or the test is fixed
here.

## How to check it

- `kv-loopback` passes in the ASan and UBSan build, with the durable scene.
- `lein test` and `run-ci-test` pass, with the new cases.
- The durable job's two runs pass in the hosted job, or a run is marked as
  above. That job starts only once the pull request is open, which is when the
  landing begins: don't hold the landing to wait for it.
- `tools/docs check` passes. `examples/README.md`, `tests/jepsen/README.md` and
  `docs/development.md` describe both modes as they are.

## After this

Writes that a power cut loses. A kill keeps the page cache and the disk's own
cache, so it never shows a missing `fdatasync`. Jepsen's tool for this is
LazyFS, a FUSE file system that drops writes not yet synced. With `O_DIRECT` it
may need a mount option or a check that it really keeps writes unsynced. The
other way is device mapper on a loop device (`dm-log-writes` or `dm-flakey`),
which needs root. GitHub's runner has root, but whether either works there
needs a probe first. Disk errors and a full disk come with the same tools.
