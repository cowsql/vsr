# Jepsen over the key-value service

A [Jepsen](https://jepsen.io) test of the service in
[examples/](../../examples/README.md). It starts three `kv serve` processes,
each on a node of its own, sends them transactions from ten `kv client`
processes, and checks that the history is strictly serializable. By default it
injects no faults; it can also partition or pause servers and check that the
group answers again after cleanup.

| File | Holds |
| --- | --- |
| `cluster` | a script that makes the nodes, and runs a command among them |
| `tcp-resume.py` | a real-socket retransmission probe independent of the service |
| `project.clj` | the versions of Clojure and Jepsen |
| `src/vsr/kv.clj` | the options, load and fault generators |
| `src/vsr/kv/nodes.clj` | the nodes' addresses, remote commands and packet filter |
| `src/vsr/kv/db.clj` | server start, pause, resume, shutdown and logs |
| `src/vsr/kv/peer_sockets.clj` | passive TCP snapshots in fault runs |
| `src/vsr/kv/client.clj` | a client: a transaction as a line, and its answer |
| `src/vsr/kv/checker.clj` | what makes a run valid |
| `test/` | tests of the checker, generators, client text and node controls |
| `run-ci`, `ci-report.clj`, `run-ci-test` | the CI runner, its report and its status and diagnostic fixtures |
| `ci-progress.clj`, `src/vsr/kv/progress_clock.clj`, `progress-fixture.c` | temporary hosted comparison report, calibration and writer fixture |

## Run it

It needs Java 21 or later, [Leiningen](https://leiningen.org) and Graphviz,
whose `dot` Elle calls when it has a cycle to draw. For partitions, `nft` (the
`nftables` package on Debian and Ubuntu) must work inside the node namespaces.
The [namespace requirements](#when-it-needs-sudo) apply to all runs. First build
the service as [examples/README.md](../../examples/README.md) says. Then, in
this directory:

```sh
lein test
```

This needs neither the service nor the nodes. It checks written histories and
server records, exercises the real Jepsen interpreter and fault packages with
stand-in clients and node effects, and checks client text and the commands for
signals and packet filtering. The socket fixtures use `ss` from iproute2 over
loopback. The first time, Leiningen downloads Jepsen.

```sh
classpath=$(lein classpath)
./cluster "$(command -v java)" -Djava.awt.headless=true \
  -Dclojure.compile.path=/dev/shm/classes -cp "$classpath" \
  clojure.main -m vsr.kv test --kv ../../build/asan/examples/kv
```

This is one fault-free run. For both faults, append `--nemesis partition,pause`;
add `--time-limit 60` to use CI's fault-phase length. Where `cluster` needs
`sudo`, put it before `./cluster`. Leiningen stays outside, since nothing in
there reaches the internet, and root has another home without your packages.
Use `--help` for the CLI's option summary.

| Option | Default | Meaning |
| --- | --- | --- |
| `--kv PATH` | none, required | the program |
| `--time-limit N` | 30 | seconds of load before final cleanup, if any |
| `--rate N` | 200 | target mean transactions per second across all workers, not a hard cap |
| `--min-ok N` | 1000 | minimum `:ok` transactions over the entire run |
| `--nemesis FAULTS` | omitted (no faults) | `partition`, `pause` or both, comma-separated |
| `--nemesis-interval N` | 10 | mean seconds between operations per selected fault package |
| `--settle N` | 15 | seconds to settle under load after final cleanup |
| `--recovery N` | 10 | seconds of recovery load after settling |
| `--min-recovery-ok N` | 500 | minimum `:ok` transactions invoked after settling |

Without faults there is no cleanup phase, settling period or recovery check.
Keep the load below the service's log budget of roughly 64,500 transaction
slots. At 200 transactions per second, CI's 60 s fault phase plus 25 s after
cleanup aims for about 17,000 transactions. Each replacement `kv client`
counts toward the group's 4096-client limit. With ten workers and a 5 s
`info timeout`, an 85 s run starts at most a few hundred clients from these
timeouts, even if they recur throughout the run.

| Exit status | Meaning |
| --- | --- |
| 0 | the run is valid |
| 1 | a part of the check refuses it |
| 2 | a part of the check couldn't tell |
| 254 | wrong arguments |
| 255 | the run itself failed, such as a server that doesn't start |

`cluster` has statuses of its own, listed below.

### One group at a time

The three servers lock 6.8 MiB of memory together. Where `ulimit -l` says 8 MiB,
which counts for all processes of a user, a second group doesn't fit: another
run, `examples/kv-loopback` or servers started by hand. The servers of the
second then end with status 1 and a message that names `RLIMIT_MEMLOCK`. A run
stops its own servers and waits for them, so the next can follow at once. After
a run that was killed the kernel takes a moment to give the memory back: start
again.

## What it does

- **Load.** Elle's list-append generator: transactions of one to four
  operations, each an append of a new integer to a key's list or a read of one,
  with at most 32 appends to a key.
- **Servers.** Each starts in a new, empty directory, and the load begins when
  all three listen and the group answers startup transactions. After the load,
  or when the run fails, shutdown sends SIGCONT before SIGTERM so a paused
  server can exit normally. SIGKILL is the fallback after 30 seconds.
- **Clients.** `ok`, `fail` and `info` from `kv client` become the operation's
  type; a reason is recorded as `:error`. The C client reports `info timeout`
  after 5 seconds without an answer. A client that ends without an answer or
  is silent for 10 seconds also produces `:info`. Jepsen replaces the process
  after `:info`.

### Faults and final cleanup

Jepsen 0.3.16's combined packages start and repair the selected faults while
load continues:

- **Partition.** Each partition start chooses `:one`, `:majorities-ring`, or
  `:bridge` with probability 1/3 each, whether or not pauses are enabled.
  - `:one` cuts both directions between one server and each of the other two,
    which can still reach each other.
  - `:majorities-ring` cuts one direction of every pair, for example
    `n1` → `n2`, `n2` → `n3`, `n3` → `n1`. The reverse links remain open,
    but TCP needs both directions, so no peer connection can communicate
    bidirectionally.
  - `:bridge` cuts just one pair of servers in both directions. Each pair is
    equally likely. The third server can still communicate with both ends
    over separate TCP connections.

  The filter drops packets from selected peer IPv4 addresses in the receiving
  server's namespace. Traffic to and from the outer client at `10.77.0.254`
  is never filtered by this Net. Packet shaping isn't supported.
- **Pause.** `:one` stops one server; `:all` stops all three. The DB sends
  SIGSTOP to each selected PID in `server.pid`, and SIGCONT to resume it.
  A pause does not stop the clients or restart a server.

`lein test` checks the bridge's firewall commands without a live network.
To observe the `:one` and `:majorities-ring` cuts without starting the
service, run the UDP probe using Python 3 and the same namespace and `nft`
setup:

```sh
./cluster "$(command -v java)" -Djava.awt.headless=true -cp "$(lein classpath)" \
  clojure.main -m vsr.kv.nodes-test
```

When `--time-limit` expires, the timed phase drains. Jepsen runs the final
repairs before continuing the same append stream under load for
`--settle + --recovery` seconds. In the history, the final operations have
aliases distinct from timed repairs: `:final-stop-partition` completes with
`:network-healed` and `:final-resume` with a map marking every node `:resumed`.
Both invocations and completions use `:nemesis` as process and `:info` as type;
only successful final completions count.

### The verdict

All applicable parts must accept the run:

| Part | Valid when |
| --- | --- |
| `:elle` | the entire history is strictly serializable, including under faults |
| `:outcomes` | at least `--min-ok` transactions are `:ok` over the entire run; without faults, none are `:fail` or `:info` |
| `:servers` | every server ran until its SIGTERM and then exited 0, and no server or client wrote a sanitizer's report |
| `:recovery` (fault runs only) | every enabled fault has a successful final repair in the history; every transaction invoked at or after the latest such completion plus `--settle` completes `:ok`, and at least `--min-recovery-ok` do so |

Recovery uses invocation time: an earlier transaction completing after the
cutoff doesn't count toward this check. A missing completion for a selected
transaction fails it. This is a quorum liveness check, not a check that each
replica is reachable, running or caught up. One server still cut off or stopped
can leave two answering, so that is not a negative control for recovery. A
refusal after a completed cleanup shows that clients did not recover within
the test's window; it does not identify whether the fault is in the test
setup, the transport or the service.

## What a run leaves

`store/latest` is the directory of the last run:

| File | Holds |
| --- | --- |
| `results.edn` | the verdict, part by part, and the number of `:ok`, `:fail` and `:info` |
| `history.txt` | every operation's start and end |
| `jepsen.log` | what the run printed |
| `elle/` | the anomalies that Elle found, if any |
| `n1/`, `n2/`, `n3/` | each server's stderr, `server.log`, and exit status, `server.exit` |
| `n*/peer-sockets.log` | timestamped peer TCP snapshots (fault runs only) |
| `n*/progress.log`, `progress-clock.edn` | temporary commit and view delivery observations with clock calibration (hosted comparison only) |
| `n*/view-aggregate` | bounded view-establishment totals at the comparison window cuts, not a view or message history |
| `comparison-options.edn` | actual workload options and the shared chooser's target weights (hosted comparison only) |
| `clients/` | the stderr of each `kv client` |

`server.early` in a node's directory says that the server had ended before its
SIGTERM. The servers' own stores are removed. After a run with `sudo`, `store/`
belongs to root.

No run can be repeated exactly: the order of things is the kernel's.

### Read peer socket samples

On each node of a fault run, read-only `ss` samples start during server setup
and repeat about once a second through the final repairs and recovery. Each
sample looks for connected IPv4 TCP sockets from the local node's address to
another server's address, with port 7000 at either end. Neither listeners nor
outer client connections count. The raw rows keep the state, queues, endpoint
addresses, socket inode and cookie (`ino:`, `sk:`), and any timer, backoff,
unacknowledged segment count (`unacked:`) and last receive age (`lastrcv:`)
that the kernel and `ss` report.

Read each row as local endpoint followed by remote endpoint. Local port 7000
is the accepted side; remote port 7000 is the dialed side. Match the reversed
endpoint pair in the other node's log at about the same time. Track the
cookie on each node across samples to avoid combining observations from
separate socket lifetimes; cookies are not a cross-node connection ID.

`begin` and `end` bracket the command in wall-clock epoch milliseconds.
Convert the GMT timestamp of `Relative time begins now` in `jepsen.log` to
epoch milliseconds and subtract it from each bound. Multiply by 1,000,000 to
compare with `:time` in `history.edn`. Do not use the store directory's time.
For a final partition heal, use the successful `:final-stop-partition`
completion with value `:network-healed`, not its invocation. This alignment
is approximate: the log has millisecond precision, the anchor is logged just
after the history clock starts, and wall-clock adjustments can shift the
comparison. A bracket that straddles the heal cannot place its rows on either
side of it.

An empty sample ending `status=ok` saw no matching sockets. A failed launch
(`error`), nonzero exit (`exit-N`), or `timeout` keeps any output and diagnostics
collected so far. Neither an unsuccessful nor a missing sample is evidence of
inactivity. Snapshots are not a packet trace: missing rows or fields, or an
unchanged counter across samples, cannot establish whether a particular
message was delivered or why the group stalled. Samples do not contribute to
the verdict.

### Read the hosted comparison traces

The reusable `jepsen-job.yml` input `progress-traces: true` configures
`--enable-jepsen-progress-trace` and requests `VSR_JEPSEN_PROGRESS_TRACE=1`
only for plan lines containing `partition`. Use the same switch in both
cohorts. Ordinary jobs and the loopback smoke test do not trace. The traces
are diagnostic; the same history and checker decide the run.

In `n*/progress.log`, a `turn` frames the counted rows with inclusive Linux
`CLOCK_MONOTONIC` nanoseconds from before dispatch to after the iteration.
Use the interval, not a row's position within it, to compare different
nodes. Within one node, row order is observation order. `C epoch view old
through` records the primary choosing a quorum-prepared prefix; `A epoch
view primary state old through` records that node's effective committed
prefix. Neither identifies a client completion. `Q` and `X` are local queue
admission and refusal; `R` is a peer MESSAGE decoded and queued to the core,
not the core voting or adopting the view. Their fields are kind, message
(`call`, `vote`, `new`), epoch, view, source, destination, op, nonce
(incarnation hi/lo and counter), offer revision (incarnation hi/lo and
sequence), last normal view, committed op and log beginning. Absent body
fields are zero. Compatible queue and decode identities cannot match an
individual retry or establish when bytes went on the wire.

`progress-clock.edn` records Jepsen's actual `System/nanoTime` history origin
on the shared Linux host (where HotSpot uses `CLOCK_MONOTONIC`). Subtract it
from both ends of a turn; the CI report rounds bounds outwards to microseconds.
The begin and end anchors also bracket the epoch-ms clock of the socket
sampler. Socket bounds allow for millisecond truncation and the anchor widths.
Their alignment assumes no intervening wall-clock step: discordant anchors
are not aligned, and agreeing ones cannot rule out a step that reversed.
The commit calculation does not use wall time.

For this fresh, fixed epoch-zero group, the frontier at a boundary is the
largest prefix chosen by a quorum before that boundary. Repeating an earlier
choice, advancing a backup to that prefix, and client replies do not move it.
After final heal **completion**, the report identifies the first choice above
the frontier and shows when nodes make it effective, or reports the minimum
coverage end or ambiguity. For each confirmed bridge, it reports the group's
frontier at the start and just before repair invocation. A turn that straddles
a boundary can make the frontier unknown. A missing trace, bad or missing
footer, counted loss, unreadable row or uncertified clock is not silence. The
writer keeps at most 1,024 observations per turn and 262,144 rows per node;
interrupted files can also be missing rows whose count is unknown.

#### View-establishment receipt

The aggregate is for the partition-only comparison, not for paused members.
The four `:views` values are marginal counts of distinct views at their
**designated primary**: accepted votes (one current nonce round, including
its own vote, reaches quorum), a valid history selected for installation,
installation made safe and entered NORMAL, and the first START_VIEW admitted
to a local SEND queue. A resent START_VIEW or a second recipient doesn't add
another view; decode, refused admission and committing work don't count for
any of the four. The deduplication is already running before heal. A view
that attained an earlier milestone before heal can still attain a *different*
milestone after it.

`:waits` counts declared view-establishment gates in **replica-nanoseconds**,
summing all three members (primary and backups); the vote-quorum gate applies
only to the primary. Reasons can overlap, so don't add them as elapsed group
time. STORE includes an unsafe view fence, the storage guards of selected
installation, and STORE standing aside in a view round or with NEW pending.
LOAD includes corresponding standing aside, a selected history's log drain,
fetch or comparison LOAD gates. ROOM is the standing-aside gate, not evidence
about other room limits. Call and vote quorum waits require the local call or
vote to be counted, respectively, and the relevant quorum still to be short
in the unselected round. Fetch retry measures the selected fetch gate waiting
for an answer or retry after the core emitted a remote request, not the age
of the transfer or proof that the request reached the wire. An in-flight
operation or retained lease alone is not a wait. The receipt doesn't observe
other causes, including application/replay, checkpoint and offer readiness,
other transfer room waits, or queue pressure. They are unmeasured, not zero.

The window begins at successful **final heal completion** in the history and
ends at the earliest complete server observation footer. A shared, sticky
three-byte gate brackets that completion and announces teardown; nothing
about members is captured at heal. Each server keeps constant-size cumulative
cuts around the boundaries, with no view keys or per-milestone timestamps.
The receipt clips wait duration to the common window and sums lower/upper
bounds. Changes of declared wait inside a turn are only timed to that whole
turn. `:unfinished` counts waits open when leaving a local view (including
shutdown) or still open at the common end; the same wait is not counted twice.
Bounds are inclusive `[lower upper]`, equal for exact totals. Coverage gives
the history-relative window and maximum widths of the node boundary brackets,
in nanoseconds. Missing, invalid or unbracketed node coverage is `:unknown`;
loss in the separate commit/delivery log does not by itself invalidate this
aggregate. No totals establish why a stage didn't advance.

Each target's log line gives the number of requested cuts in the history and
an unordered list of active durations, including `unknown` entries. A duration
covers the fully installed cut, from successful start completion to confirmed
repair's invocation, not the time spent applying or removing rules. If a repair
is not confirmed, later additive starts cannot establish a separate active
interval until a repair is confirmed. Duration lines round to milliseconds;
`history.edn` has the nanosecond timestamps.

For runs with a verified checker receipt, the CI log gives trace coverage and
loss, new choices and effective progress, queued and decoded view traffic by
direction, and socket sample coverage, on-timer/backoff and receive counters
by endpoint orientation and socket identity. The store archive retains the
raw observations; summary counts and absent receives alone do not prove a
network cause.

## The nodes

`cluster` runs a command on a network of three nodes, made of Linux
namespaces on this host. It needs no machines, SSH or containers, and leaves
nothing on the host.

```text
tests/jepsen/cluster COMMAND [ARGUMENT...]
```

### What it makes

COMMAND runs in network, mount and PID namespaces of its own, the outer
namespace. Each node is one more network namespace, linked to a bridge in the
outer one:

| Name | Address | Where |
| --- | --- | --- |
| bridge | 10.77.0.254/24 | the outer namespace, where COMMAND runs |
| `n1` | 10.77.0.1/24 | its own network namespace |
| `n2` | 10.77.0.2/24 | its own network namespace |
| `n3` | 10.77.0.3/24 | its own network namespace |

`VSR_NETNS` in COMMAND's environment names a directory with the files `n1`,
`n2` and `n3`, one for each node's namespace. A program runs on a node with:

```sh
nsenter --net="$VSR_NETNS/n1" PROGRAM
```

- Each namespace has its loopback interface up. None reaches the host's
  network or the internet, so download what COMMAND needs first.
- The nodes share everything but the network: the host's files, COMMAND's
  processes and its `/proc`. Give each node's program its own directory.
- `/dev/shm` is new and private, and holds the directory of `VSR_NETNS`. Other
  files that COMMAND writes are the host's, and stay.

### Try it

From the repository root, a shell in the outer namespace:

```sh
tests/jepsen/cluster sh
```

In that shell, node 1 reaches node 2 with:

```sh
nsenter --net="$VSR_NETNS/n1" ping -c 1 10.77.0.2
```

`exit` ends the shell, and the network with it.

### When it needs `sudo`

Run by a user other than root, the script also makes a user namespace, in
which COMMAND runs as root but has only the user's rights on the host. Some
systems don't allow that. Ubuntu restricts it through AppArmor, and a
container often refuses it. The script then runs nothing, says so in one line
and exits 77. Run it with `sudo` there:

```sh
sudo tests/jepsen/cluster COMMAND
```

COMMAND is then the host's root, in the environment `sudo` gives it, and root
owns the files it writes.

The script needs `ip`, of iproute2, and util-linux's `mount`, `nsenter`,
`setpriv` and `unshare`.

### How it ends

The script exits with COMMAND's status, or with 128 and the signal's number
when a signal ended COMMAND. Its own statuses are:

| Status | Meaning |
| --- | --- |
| 1 | the namespaces or the network couldn't be made; the line before says why |
| 2 | there was no COMMAND, or it starts with `-` |
| 77 | the system doesn't allow user namespaces: use `sudo` |
| 126, 127 | COMMAND couldn't be run or wasn't found, as in a shell |

When COMMAND ends, so does every process it left behind, on every node. A
signal that ends the script, SIGKILL included, ends COMMAND and the rest
at once, with SIGKILL. A program that needs time to stop has to be stopped by
COMMAND.

### Measure TCP resume after a cut

From the repository root, with Python 3.12 or later and `nftables`:

```sh
timeout --kill-after=1s 58s tests/jepsen/cluster python3 tests/jepsen/tcp-resume.py
```

If `cluster` requires privileges, put `sudo` before `timeout` so the watchdog
can stop the probe and its namespaces. The probe compares the default
`TCP_RTO_MAX_MS` with a 1000 ms cap on two established connections from `n1`
to `n2`. It leaves both with unacknowledged bytes for at least 20 seconds
under the same two-way packet drop. It prints the kernel, both option readbacks,
and the sender namespace's raised `tcp_retries2` alongside its original value.
That temporary retry budget is shared by the two sockets; it keeps the probe
about surviving connections, not exhaustion or redial.

The output identifies the byte received on each original connection and gives
ranges for the cut duration and the time from heal to first receipt. The ranges
bracket the kernel's atomic filter changes between starting `nft` and its
successful exit, all on the same monotonic clock. Setup failures, dead sockets and
missing bytes fail the probe; they do not supply timing samples. This measures
TCP delivery, not view changes or quorum recovery.

## In CI

Both Jepsen workflows run nightly and can be started by hand. On pull
requests, `jepsen.yml` ignores `**.md` and `docs/**`; `jepsen-faults.yml`
selects `examples/**`, `tests/jepsen/**` and `.github/workflows/jepsen*.yml`.
A library-only change runs the fault-free plan; a change only to this README
runs the fault plan, not the fault-free plan.

| Workflow | Runs, in order | Time limit per run | Artifact |
| --- | --- | --- | --- |
| `jepsen.yml` | three strict runs without `--nemesis` | 30 s of load | `jepsen-store` |
| `jepsen-faults.yml` | strict runs: `partition`, `pause`, `partition,pause` | 60 s before cleanup; other options use defaults | `jepsen-faults-store` |
| `jepsen-faults.yml` (PR only, temporary baseline) | two batches of five random `partition` trials each, all strict | 60 s before cleanup; other options use defaults | `jepsen-partition-baseline-{1,2}-ATTEMPT` |

Both workflows call `jepsen-job.yml` with the run list, time limit and artifact name. Each
20-minute job checks `cluster` (including whether it needs `sudo`, connectivity,
exit statuses and cleanup). It logs the transport probe in **Measure TCP resume
after heal**, prepares the ASan/UBSan build, runs `examples/kv-loopback` (a skip
fails the job), and runs `lein test` with pinned Leiningen and the `run-ci-test`
status and diagnostic fixtures. The report in the run step logs each run's
counts, fault windows, slow or unsuccessful client operations and server log
excerpts. For fault evidence, look for a view change or affected operations
during a partition, and a client stall during a pause; a scheduled event alone
doesn't show an effect. The job attempts to archive `store/` even on failure,
with each invocation kept in its own directory inside the archive.

All listed runs are strict: a checker refusal fails the job. The runner also
supports marking a fault run with an existing open record, naming the record
in the job summary whether the checker passes or gives a verified refusal.
Setup, startup and cluster errors, and missing or contradictory checker
receipts, still fail the job.

The first baseline batch publishes the traced `kv` binary for the second batch
to run byte-for-byte. In each batch's **Run Jepsen plan** log, the identity line
links each run to its archive. For a complete receipt, open
`store/ci.*/TRIAL/` in that archive: `identity` records the commit, binary digest,
batch, trial and CI IDs, `verdict` is the JVM exit status, and `report.log` has
the same diagnostics as the CI log. `store/latest/` under the trial has the
checker results, comparison options, history, and raw observations.

The comparison's one-line `store/ci.*/TRIAL/receipt.txt` pairs the verified
checker status (or `unverified`) and runner outcome with a compact EDN
evidence map. The ordered `store/ci.*/trial-index.txt` concatenates all planned
receipts, including missing trials with reasons, and is also printed as the
last block of **Run Jepsen plan** independently of `report.log`. An unavailable
measurement does not excuse a checker or infrastructure failure.
