# A key-value service, and Jepsen over its processes: the happy path

## What it is for

Two things, the second on top of the first:

1. `examples/kv`, a standalone key-value service on the io_uring host: the
   first real application of the public API. It has nothing to do with
   Jepsen, and a script tries it over loopback.
2. A Jepsen test that runs three of these processes in network namespaces, in
   a GitHub job.

This goal puts the infrastructure in place. It injects **no faults**. Faults
come in later goals, one family at a time.

It fills a stated gap: `docs/design/testing.md` says the seeded I/O scheduler
doesn't run real rings, and that no layer but the scripted I/O world does.

## Settled

- `make examples/kv` builds the service. It is an example in its own right: it
  links `src/libvsr.a`, includes only the public headers and its own, and uses
  nothing from `tests/` or `src/`.
- `examples/` is for real-world examples only. They are not built or run by
  `make`, `make check` or `ci.yml`; the Jepsen job builds and exercises them.
  That one can break unseen by other pull requests is accepted.
- What is in `examples/` today moves to `tests/` and keeps running under
  `make check`.
- A script tries the service over loopback, without Jepsen.
- The group has three full members and runs in `VSR_REPLICATED` mode, with
  `VSR_START_NEW` on empty directories for every run.
- Jepsen drives a small C client built on `include/vsr-client.h`, one process
  per Jepsen client, over stdin and stdout. No protocol logic in Clojure.
- No faults, no restarts, no snapshots, no membership changes.
- No machines, SSH or Docker: network namespaces on one host.

## What doesn't change

The library: `src/` and `include/` stay as they are. If the work finds a bug
in them, report it and give it a record in `docs/design/open/`; don't fix it
here. The six walkthroughs and the tests keep doing what they do, the
schedules of recorded seeds included.

## Layout

| File | Holds |
| --- | --- |
| `tests/walkthroughs/` | the six programs of today's `examples/`, with `common.c`, `common.h` and their README |
| `tests/lib/` | today's `examples/kv.c` and `kv.h`, under a clearer name |
| `examples/README.md` | new: the real-world examples, and how to build and run them |
| `examples/kv.c` and its own files beside it, `examples/kv-*.c` | the program: `kv serve` is a node, `kv client` a client |
| `examples/kv-loopback` | shell script: tries the service over loopback |
| `tests/jepsen/cluster` | shell script: makes and removes the namespaces, and runs a command inside |
| `tests/jepsen/project.clj`, `src/`, `test/` | the Jepsen test |
| `tests/jepsen/README.md` | how to run it, on a workstation and in CI |

One program with two commands, so that one target builds all a user needs.

**Trap:** don't put the sources in a directory `examples/kv/`. The program has
that path in the build tree, and Automake would want a directory of the same
name there for its objects.

**Build:** list the program in Automake's `EXTRA_PROGRAMS`: it is built only
when named, and `make dist` still ships its sources. Keep it out of
`noinst_PROGRAMS`, `check_PROGRAMS` and `TESTS`, and have `make clean` remove
it.

## Parts

### 0. Make room in `examples/`

A move alone, with no change of behavior. It comes first, since the service
takes the name of a file that is there today.

- The programs `replication`, `failover`, `checkpoint`, `epochs`, `reads` and
  `witness`, with `common.c`, `common.h` and the README, go to
  `tests/walkthroughs/`. `make check` builds and runs them as it does now:
  they belong in `check_PROGRAMS`, and so in `TESTS`, as a layer of their own.
  The six took under half a second together in a recent CI run.
- `kv.c` and `kv.h` are a fixture, a map of at most 32 keys that implements
  `struct mem_application` of `tests/lib/memory_cluster.h`. The walkthroughs,
  `tests/integration/kv_world.c` and `tests/fuzzy/iocluster_clients.c` use it,
  and `tests/unit/linearize.c` follows its semantics. They go to `tests/lib/`
  under a name that says what they are. `docs/design/harnesses.md` lists them
  in its `Covers:` line.
- The Test step of `ci.yml` runs each executable that `find tests examples`
  gives. Make that `find tests`.
- Correct every mention. They are in `AGENTS.md`, `CODING.md`, `README.md`,
  `Makefile.am`, `configure.ac`, `docs/development.md`, `tests/README.md`,
  these files of `docs/design/`: `client.md`, `harnesses.md`, `iocluster.md`,
  `iocluster-members.md`, `testing.md` and `open/test-maximum-size-results.md`,
  and the comments and includes of `tests/fuzzy/iocluster*`,
  `tests/integration/kv_world.c`, `tests/lib/io_world.h` and
  `tests/unit/linearize.c`.

### 1. The application

A map from keys to lists of integers. One command is a transaction of one to
four operations, each an `append KEY INTEGER` or a `get KEY`. It executes
whole, in order, and its result holds the lists that its reads saw.

Appends to lists, not plain values, because Elle then sees every lost, doubled
or reordered write.

It is deterministic, with fixed limits (keys, integers in a list, operations).
A command that would pass a limit changes nothing and returns an error code
as its result, the same on every replica. It never aborts on a command.

### 2. The server, `kv serve`

One process, one engine, one replica, one thread, over `vsr_io_run` and its
hooks. Its arguments give its node, its store directory, every node's peer
address and its own client address. It logs to stderr: its start, each change
of state, view or primary, any `waiting` or failure, and its stop.

- **Clients** connect to a listener of the server's own, on the engine's
  executor, with the server's own owner tag and slots. The library has no
  client surface (decisions/no-client-facing-surface).
- **One request at a time for each connection**, with the number of
  connections at most `pending_requests` and `limits.events`. The server
  offers a COMPLETE before any REQUEST. This keeps clear of
  open/run-loop-completion-behind-requests.
- **Every transaction is a logged command**, also one that only reads. Read
  barriers come in a later goal.
- **It never forwards.** It sends the core's reply back, status, view, primary
  and epoch included (decisions/topology-aware-clients). The group is fixed, so
  the reply carries no membership; `vsr-client.h` accepts NULL.
- **INSTALL without a checkpoint** resets the application: a full replica gets
  one before its first APPLY.
- **Snapshots aren't supported.** `checkpoint_interval` is 0 and the log is
  large enough for a run. Any other snapshot operation ends the process with
  a message and a nonzero status, so that nobody takes it for covered. The
  README says so.
- **SIGTERM** stops it in the documented order (STOP, detach, close, deinit)
  and it exits 0, so that ASan's leak check runs.
- A failed replica or engine ends the process with a nonzero status.

**Trap:** registered memory counts against `RLIMIT_MEMLOCK` per user, so the
three nodes share one allowance, often 8 MiB. Keep the pool and the tail ring
small enough for three to fit.

**Timeouts:** start from a heartbeat of 50 ms and a view timeout of 1 s. The
CI runner is shared and the build has ASan, and a view change in a run without
faults is noise.

### 3. The client, `kv client`

One process, one lane, one fresh 128-bit incarnation from `getrandom`. Its
arguments give every node's client address. It reads one transaction per
line, and answers each with one line before it reads the next:

| Answer | Meaning | Jepsen |
| --- | --- | --- |
| `ok` and the operations, reads filled in | executed | `:ok` |
| `fail` and a reason | certainly not executed | `:fail` |
| `info` and a reason | unknown | `:info` |

- `vsr-client.h` decides every retry, redirect and backoff. The client only
  connects, sends, receives and keeps time.
- After 5 s without an answer it says `info` and exits. Jepsen then starts a
  new process, and so a new incarnation.
- `fail` is only for `INVALID` and for an application limit. `STALE_REQUEST`
  is `info`, since the request may have executed. So is `LIMIT`, because of
  open/limit-from-deposed-primary.
- Set `max_clients` well above the client processes of a run: an incarnation is
  never forgotten.

### 4. The loopback script, `examples/kv-loopback`

It starts three servers on loopback in a temporary directory, runs a few
transactions from two clients, checks the answers, sends SIGTERM and checks
every exit status. It always stops what it started. It needs no privileges, no
namespaces and no Java.

It is the example's demonstration and the fast loop for parts 1 to 3. `make
check` doesn't run it; the Jepsen job runs it first, before Jepsen. It exits
77 when there is no ring, which the job counts as a failure. It waits for
conditions, never for a fixed time.

### 5. The namespaces

`cluster` runs a command inside one outer network and mount namespace. In
there it makes a bridge, and for each node a network namespace with one veth
pair on the bridge and a fixed address. The Jepsen process and the clients
stay in the outer namespace, on the bridge. Everything disappears when the
command ends, also after a failure.

Where the system allows it, the outer namespace is also a user namespace, and
no privileges are needed. Otherwise the same script runs under `sudo`.

The second form has a precedent: the workflow of `canonical/jepsen.dqlite` ran
`unshare -p -n -m` and `nsenter` with `sudo`, in a `--privileged` container on
`ubuntu-22.04`. It had no user namespace, so that form, and either on
`ubuntu-26.04`, is still to be shown.

**Prove this first**, on the runner, before the Jepsen code: three servers in
namespaces, one client, one transaction. The chat's sandbox couldn't create a
namespace.

### 6. The Jepsen test

- Jepsen 0.3.16, the latest release on Clojars on 2026-12-18, pinned in
  `project.clj`.
- A `Remote` of our own runs a node's commands in its namespace with `nsenter`.
  `jepsen.dqlite` does the same. The OS and the network do nothing for now.
- The database starts the three servers, waits until a transaction commits,
  stops them with SIGTERM at the end and collects their logs.
- The workload is Elle's list-append, checked for `:strict-serializable`. Its
  limit of writes per key stays below the application's limit of a list.
- A run passes when Elle accepts the history, every server was alive until its
  SIGTERM and then exited 0, no sanitizer reported anything, and at least a
  stated number of transactions are `:ok`. Without faults, a `:fail` or an
  `:info` also fails the run.
- **Show that the check bites.** `lein test` gives the checker a few written
  histories (a lost append, a doubled append, a stale read) and expects each to
  be refused.

### 7. The workflow

`.github/workflows/jepsen.yml`, one job on `ubuntu-26.04`, the runner of
`ci.yml`:

1. Build the library and `examples/kv`, with ASan and UBSan as `ci.yml` does.
2. Get Leiningen at a pinned version with a checked hash, and cache the Maven
   packages. The downloads come before the namespace, which has no internet.
3. Run `examples/kv-loopback`.
4. Run `lein test`, then three runs of 30 s, each into a fresh directory.
5. Keep Jepsen's `store/` and the servers' logs as an artifact, always.

It runs nightly, by hand, and on pull requests that change `examples/`,
`tests/jepsen/` or the workflow. The last is needed because GitHub offers a
workflow by hand or on a schedule only once it is on the default branch, so
nothing else could test this goal before it lands. Other pull requests don't
wait for it. Give the job a limit of 20 minutes.

### 8. The documents

- `examples/README.md` and `README.md`: the service, how to run it by hand with
  three terminals, what it doesn't do, and that `make check` doesn't build it.
- `docs/design/testing.md`: the walkthroughs as a test layer; the Jepsen layer
  with the loopback script, what it proves and what it doesn't.
- `tests/README.md`: `tests/walkthroughs/`, `tests/jepsen/` and the moved
  fixture.
- `docs/development.md`: how to build the example and run Jepsen.
- `AGENTS.md`: what `examples/` and `tests/` hold now.
- `Makefile.am`: `EXTRA_DIST` for what `make dist` needs. `make shellcheck`
  covers the new scripts.

Decision records for what lasts: the C client under Jepsen, nodes as
namespaces, and examples outside `make check`.

## How to check the whole

1. `make examples/kv` in a fresh build directory builds the service; `make` and
   `make check` there don't.
2. `make check` passes and runs the six walkthroughs from their new place.
3. No file of the service includes anything from `tests/` or `src/`.
4. `tools/docs check` passes.
5. The workflow passes on the goal's own pull request, with three valid runs.
   The report gives the number of `:ok` transactions of each, and the job's
   duration.
6. One run with the server broken on purpose (an APPLY that drops an append) is
   refused. This is done once by hand, reported, and not kept in the tree.

## Later goals, not part of this one

1. Kill, pause and partitions. Restarts under `VSR_REPLICATED` keep to the
   failure model: at most `f` members at once may owe a recovery.
2. `VSR_DURABLE`, then disk faults: a full tmpfs, damaged files, and a wrapper
   around the executor for I/O errors and unsynced writes lost at a kill.
3. Read barriers, snapshots, then membership changes.

## Open questions

None.
