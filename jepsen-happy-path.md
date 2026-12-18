# Jepsen over real processes: the happy path

## What it is for

Run a group of three real processes, on real rings and real TCP, under
Jepsen, in a GitHub job. This goal puts the infrastructure in place: a
server, a client, network namespaces, a Jepsen test and a workflow. It
injects **no faults**. Faults come in later goals, one family at a time.

It fills a stated gap: `docs/design/testing.md` says the seeded I/O scheduler
doesn't run real rings, and that no layer but the scripted I/O world does.

## Settled

- The group has three full members and runs in `VSR_REPLICATED` mode, with
  `VSR_START_NEW` on empty directories for every run.
- Jepsen drives a small C client built on `include/vsr-client.h`, one process
  per Jepsen client, over stdin and stdout. No protocol logic in Clojure.
- No faults, no restarts, no snapshots, no membership changes.
- No machines, SSH or Docker: network namespaces on one host.

## What doesn't change

The library: `src/` and `include/` stay as they are. If the work finds a bug
in them, report it and give it a record in `docs/design/open/`; don't fix it
here. The existing examples and tests stay too.

## Layout

Everything goes in `tests/jepsen/`, since `tests/README.md` keeps all tests
and drivers under `tests/`.

| File | Holds |
| --- | --- |
| `server.c` | the server process |
| `client.c` | the client process |
| `lists.c`, `lists.h` | the application: a map from integer keys to lists of integers |
| `wire.c`, `wire.h` | the format between client and server |
| `cluster` | shell script: makes and removes the namespaces, and runs a command inside |
| `project.clj`, `src/`, `test/` | the Jepsen test |
| `README.md` | how to run it, on a workstation and in CI |

**Trap:** the Test step of `.github/workflows/ci.yml` runs every executable
it finds under `tests` and `examples` in the build tree. The two programs need
arguments, so leave `tests/jepsen/` out of that `find`.

## Parts

### 1. The application

One command is a transaction of one to four operations, each an append of an
integer to a key's list or a read of a key's list. It executes whole, in
order, and its result holds the lists that its reads saw.

It is deterministic, with fixed limits (keys, integers in a list, operations).
A command that would pass a limit changes nothing and returns an error code
as its result, the same on every replica.

### 2. The server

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
  a message and a nonzero status, so that nobody takes it for covered.
- **SIGTERM** stops it in the documented order (STOP, detach, close, deinit)
  and it exits 0, so that ASan's leak check runs.
- A failed replica or engine ends the process with a nonzero status.

**Trap:** registered memory counts against `RLIMIT_MEMLOCK` per user, so the
three nodes share one allowance, often 8 MiB. Keep the pool and the tail ring
small enough for three to fit, or have `cluster` raise the limit. Say which in
the README.

**Timeouts:** start from a heartbeat of 50 ms and a view timeout of 1 s. The
CI runner is shared and the build has ASan, and a view change in a run without
faults is noise.

### 3. The client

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

### 4. A smoke test without Jepsen

`tests/integration/processes.c`, in `make check`: start three servers and a
client over loopback in a temporary directory, run a few transactions from two
clients, check the results, send SIGTERM and check every exit status. It skips
with 77 when there is no ring. It needs no namespaces and no Java, so it is
the fast loop for parts 1 to 3, and every pull request runs it.

### 5. The namespaces

`cluster` runs a command inside one outer user, network and mount namespace.
In there it makes a bridge, and for each node a network namespace with one
veth pair on the bridge and a fixed address. The Jepsen process and the clients
stay in the outer namespace, on the bridge. Everything disappears when the
command ends, also after a failure.

It takes no privileges where the system allows unprivileged user namespaces.
Ubuntu may refuse them; CI then uses `sudo`, through the same script.

**Prove this first**, on the runner, before the Jepsen code: three servers in
namespaces, one client, one transaction. It is the part nobody has run yet.
The chat's sandbox couldn't create a namespace.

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

1. Build the library and the two programs, with ASan and UBSan as `ci.yml`
   does.
2. Get Leiningen at a pinned version with a checked hash, and cache the Maven
   packages. The downloads come before the namespace, which has no internet.
3. Run `lein test`, then three runs of 30 s, each into a fresh directory.
4. Keep Jepsen's `store/` and the servers' logs as an artifact, always.

It runs nightly, by hand, and on pull requests that change `tests/jepsen/`
or the workflow. The last is needed because GitHub offers a workflow by hand
or on a schedule only once it is on the default branch, so nothing else could
test this goal before it lands. Other pull requests don't wait for it.
Give the job a limit of 20 minutes.

### 8. The documents

- `docs/design/testing.md`: the new layer, what it proves and what it doesn't.
- `tests/README.md`: the directory, and the smoke test.
- `docs/development.md`: how to run it.
- `Makefile.am`: the programs, and `EXTRA_DIST` for what `make dist` needs.

Decision records for what lasts: the C client under Jepsen, and nodes as
namespaces.

## How to check the whole

1. `make check` passes, the smoke test included, not skipped on the runner.
2. `tools/docs check` passes.
3. The workflow passes on the goal's own pull request, with three valid runs.
   The report gives the number of `:ok` transactions of each, and the job's
   duration.
4. One run with the server broken on purpose (an APPLY that drops an append) is
   refused. This is done once by hand, reported, and not kept in the tree.

## Later goals, not part of this one

1. Kill, pause and partitions. Restarts under `VSR_REPLICATED` keep to the
   failure model: at most `f` members at once may owe a recovery.
2. `VSR_DURABLE`, then disk faults: a full tmpfs, damaged files, and a wrapper
   around the executor for I/O errors and unsynced writes lost at a kill.
3. Read barriers, snapshots, then membership changes.

## Open questions

None.
