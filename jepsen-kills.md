# Kill servers under Jepsen, and bring them back

## What it is for

Jepsen cuts the network and pauses servers, but no server has ever died in it.
`examples/kv` can't restart: `kv serve` only founds a group, and refuses a
directory where a node ran. So the path that brings a crashed replica back,
quorum recovery, runs only in the simulation and the unit tests.

This goal lets a server of the example come back, and adds a third fault,
`kill`: SIGKILL to a server, then a restart, with its log or without it. The
restart without it is a lost disk, the first and cheapest disk failure.

## Settled

- The service stays `VSR_REPLICATED`, with three full members, no snapshots and
  no membership changes. `VSR_DURABLE` and failing disks are the next step.
- The fault-free job stays as it is, on every pull request but docs-only ones.
  Kills run where the other faults do: nightly, by hand, and on pull requests
  that touch `examples/`, `tests/jepsen/` or a Jepsen workflow.
- A library defect that a run finds isn't fixed here. See "If a run finds a
  defect".

## The rule that shapes the test

Under `VSR_REPLICATED` a restarted replica owes a quorum recovery, whatever its
disk still holds (docs/protocol.md "Restart and persistence"). It recovers from
`n - f` other members, which here is both of the others. Until then it neither
votes nor answers for its history, and the group survives one such member.

So **only one server at a time may be without its state**. A server may be
killed only when each of the other two has completed its recovery since its own
last start, or never restarted. Killing a second one earlier loses the group by
contract: a run that did it would fail and prove nothing about vsr. Killing the
*same* server again while it recovers is allowed, and wanted.

"Completed its recovery" means that the server reported the NORMAL state after
that start. A server that answers clients proves nothing: the other two do that
alone.

## Parts

### 1. `kv recover`

`kv recover` takes the arguments of `kv serve` and starts the node with
`VSR_START_RECOVER`. The directory exists, and holds the node's earlier log or
nothing. `kv serve` still founds a group with `VSR_START_NEW` and still refuses
a used directory.

The operator says which one it is. The program must not choose by looking at the
directory: an empty one may be a lost disk, and a member that lost its state and
starts as new can lose an answered write (`include/vsr.h`, `vsr_start_mode`).

`examples/README.md` replaces its "Restarts" limit with how to bring a server
back, and says plainly:
- a server comes back only while both others run and reach it;
- if two are down or still recovering at once, the group is lost, even with
  every log intact, because this service runs `VSR_REPLICATED`;
- never `kv serve` a node of an existing group again.

`kv-loopback` gains one short scene: kill a server, append while it is down,
recover it with its log, and wait until it reports NORMAL. Then kill another
one, which leaves the recovered server in every quorum, and check that earlier
and new appends are read back. Then recover that one from an emptied directory.
This runs on every pull request, since the fault-free job runs `kv-loopback`.

### 2. The `kill` fault

`--nemesis` takes `kill` beside `partition` and `pause`, in any combination.

- A kill is SIGKILL to one server, chosen so that every server gets its turn.
  With three servers that also covers the primary.
- A restart is `kv recover`, alternately over the log that was left and over an
  emptied directory. The history says which.
- The rule above is checked when the kill is about to happen, in the same place
  that sends the signal. A kill that isn't allowed then does nothing and says so
  in the history. Waiting there instead would hold back the repair of a
  partition that keeps the server from recovering.
- The start waits for the old process to end. Some restarts can meet memory the
  old ring still locks (`tests/jepsen/README.md` "One group at a time"): the
  test copes with that, not the server, and only for that failure.
- A pause or resume that finds its server killed is a reported no-op, not an
  error.
- The final repairs heal, resume, and start whatever is down. Then the load
  goes on through settling and recovery as today.

Jepsen's own `:kill` package may kill several servers and knows nothing of
recovery, so it doesn't fit as it is. How to generate the kills is the
builder's choice.

### 3. The check

- `:elle` stays: strict serializability over the whole history. A lost answered
  write shows here.
- `:servers` still refuses a server that ended by itself. Each start keeps its
  own log and exit status. A start that the test killed must have ended by
  SIGKILL, and the last start of each server must exit 0 at SIGTERM. No start
  may have written a sanitizer's report.
- `:recovery` also needs the final start's successful completion.
- A new part, `:rejoined`: every restarted server that wasn't killed again
  reported NORMAL before the load ended. Without it a server that never comes
  back passes unseen, since two are enough to answer.
- A new part, `:kills`, for runs with `kill`: no kill broke the rule, and no
  restart set a log aside. Nothing here damages a disk, so a log set aside
  (docs/design/decisions/damage-is-a-lost-disk.md) would be a defect.
- A `kill` run alone also needs at least one kill of each server and one restart
  of each kind. A run that killed too little must not pass as proof.

`lein test` gets a written history or record for each way a part can refuse:
an exit the test didn't cause, a server that never reports NORMAL, a kill while
another server still recovers, a log set aside, and too few kills. It also
covers a refused kill, a pause of a killed server, and the final repairs with a
server down.

### 4. CI

`jepsen-faults.yml` adds two strict runs of 60 s: `kill`, and
`partition,pause,kill`. `run-ci` accepts the new names, and `ci-report.clj`
prints for each kill the server, whether the log was kept, the time it was down
and the time from its start to NORMAL. At about 90 s a run, the job on
pull request 367 took about 6 minutes, so this makes it about 9 of the 20 it is
allowed.

## What to measure and report

- The longest time from start to NORMAL, for each kind of restart, with the
  number of committed entries at that moment. Recovery rebuilds the application
  from the whole log, four entries at a time here, and the log is never trimmed,
  so this time grows with the log. Say how it grows. Don't tune the service to
  hide it.
- Whether the group kept answering while a server was down and recovering: the
  longest gap without an `:ok`, separately for a killed primary and backup.

## A point to settle while building

Closing a ring is asynchronous (docs/design/io/uring.md, invariant 3), and that
holds for a killed process too. A write that the dead process had in flight
might then reach the log after the next process has started to read or write it.
Nothing I found in the documents says what a host must wait for before it starts
over the same directory. This comes from reading, not from a failure.

Find out whether it can happen. If it can, say so in the contract, or record an
open problem in `docs/design/open/`. The test itself keeps a server down for at
least a second, so its runs don't depend on the answer.

## What doesn't change

- Nothing under `src/` or `include/`, except a comment if the point above
  needs one.
- `make`, `make check` and `ci.yml` still don't build `examples/kv`.
- Runs with no faults, `partition`, `pause` and `partition,pause`: same load,
  same verdict.
- `tests/jepsen/cluster`.

## If a run finds a defect

The goal doesn't fix it in the library. It lands the test, writes the defect as
an open problem in `docs/design/open/`, marks that run with the record's name,
and says so first in its result. A defect in `examples/` or the test is fixed
here. A failure that breaks the rule above is a defect of the test.

## How to check it

- `kv-loopback` passes in the ASan and UBSan build, with the new scene.
- `lein test` and `run-ci-test` pass, with the new cases.
- The five fault runs pass in the hosted job, or a run is marked as above. That
  job starts only once the pull request is open, which is when the landing
  begins: don't hold the landing to wait for it.
- `tools/docs check` passes. `examples/README.md`, `tests/jepsen/README.md` and
  `docs/development.md` describe kills and restarts as they are.
- If the builder's machine can't run the namespaces, the result says that no
  live kill run was seen.

## After this

`VSR_DURABLE`, where all three servers may be killed at once and must come back
from their own disks. Then disks that fail: errors, a full disk, and writes lost
at a power cut. Those need a trick below the file system, and whether GitHub's
runner allows it has to be tried first.
