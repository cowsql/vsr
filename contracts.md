# Contracts of the goal's changes

Binding while the goal runs; it never lands, so no file of the repository
cites it. `jepsen-happy-path.md` is the request. Where the two differ, this
file says why.

## 1. Files

| File | Holds |
| --- | --- |
| `examples/kv.c` | `main`: the commands `serve` and `client`, and the usage text |
| `examples/kv-*.c`, `examples/kv*.h` | the application, the server, the client and the bytes between them; the split is the implementer's |
| `examples/kv-loopback` | the loopback script |
| `examples/README.md` | the service for people |
| `tests/jepsen/cluster` | the namespaces script |
| `tests/jepsen/README.md` | how to run the Jepsen test |
| `tests/jepsen/project.clj`, `src/`, `test/` | the Jepsen test |
| `.github/workflows/jepsen.yml` | the job |

No source directory `examples/kv/`: the program has that path in the build
tree.

## 2. A transaction

One text form is the line a client reads, the command in the log and, with
the reads filled in, the result. Nothing is encoded twice.

```text
transaction = operation *3( "; " operation )
operation   = "append " KEY " " INTEGER / "get " KEY
result      = the same operations, each get followed by " " INTEGER for each
              integer of its list, oldest first; nothing for an absent key
```

- KEY is 1 to 32 letters, digits, `-`, `_` or `.`.
- INTEGER is a signed 64-bit decimal in its one shortest form: no `+`, no
  leading zero, no `-0`.
- Separators are exactly as written. Anything else is a syntax error.

| Limit | Value |
| --- | --- |
| operations in a transaction | 4 |
| keys | 4096 |
| integers in a list | 50 |
| command bytes (`command_bytes`) | 256 |
| result bytes (`result_bytes`) | 4352 |

The longest command is 246 bytes and the longest result 4350, so a legal
transaction never passes the last two.

The operations run in order, and a `get` sees the appends before it in its own
transaction. A `get` never creates a key.

| `vsr_value.code` | Meaning | Data |
| --- | --- | --- |
| 0 | executed whole | the result |
| 1 | syntax error, nothing changed | none |
| 2 | a limit would be passed, nothing changed | none |

The application decides 1 and 2, on every replica alike. It never aborts on a
command.

Example: `append x 1; get x; append y -7; get z` on an empty map gives
`append x 1; get x 1; append y -7; get z`.

## 3. `kv serve`

```text
kv serve NODE DIRECTORY CLIENT-ADDRESS PEER-1 PEER-2 PEER-3
```

NODE is 1, 2 or 3. An address is `A.B.C.D:PORT`. PEER-i is node i's peer
address, its own included; node i hosts replica i. DIRECTORY exists and is
empty.

| Exit status | When |
| --- | --- |
| 0 | SIGTERM or SIGINT, after the documented stop |
| 1 | a failed replica or engine, an unsupported snapshot operation, or a start that failed |
| 2 | wrong arguments |
| 77 | this machine can't make a ring (`-ENOSYS` or `-EPERM`) |

Every log line goes to stderr and begins `kv NODE: `. The wording is for
people; no script reads it.

Rules:

1. At most 16 client connections. `pending_requests` and `limits.events` are
   at least that. Connections alone don't bound the engine's queue: a retry
   frees the place of an attempt that may still be queued. So the server also
   counts the requests the core may not have taken yet, and submits one only
   while they are fewer than `limits.events` (`take_request` in
   `examples/kv-server.c`). So a REQUEST is never refused with `AGAIN`, and a
   COMPLETE never waits behind one (open/run-loop-completion-behind-requests).
   Within one step the COMPLETEs come first too.
2. A route is generation-qualified. A retry of a pending request moves its
   reply to the retry's route and the older one hears nothing (docs/vsr-api.md
   "Requests, replies, and reads"), so a server that submits a client and
   number again forgets the older route. A request that repeats a waiting ID
   with other bytes gets its connection closed, not the core's `INVALID`: the
   core would keep the older route. `kv client` never sends one.
3. A request's bytes, and an APPLY's results, stay as they are until the
   RELEASE of their lease, which may come long after the reply: the core's
   caches hold them. They need places of their own, not the connection's.
4. `checkpoint_interval` is 0. A full log still makes the core ask for a
   checkpoint, which ends the process with status 1 and a message that says
   so. The log and `max_entries` hold at least 60,000 transactions. Not every
   server ends this way: the last one can stay behind without a quorum, and
   runs until it is stopped.
5. `max_clients` is at least 1024.
6. Registered memory, the pool and the tail ring together, is at most
   2.5 MiB a node; as built it is 2280 KiB. Where `RLIMIT_MEMLOCK` is 8 MiB,
   one user has room for one group, not two. After a server was killed the
   kernel returns its memory a little later, so a group started at once can
   end with status 1 and a message that names `RLIMIT_MEMLOCK`. After a clean
   stop that wasn't seen.
7. Heartbeat 50 ms, view timeout 1 s.

## 4. `kv client`

```text
kv client CLIENT-ADDRESS-1 CLIENT-ADDRESS-2 CLIENT-ADDRESS-3
```

One transaction per line of stdin, one answer per line of stdout, flushed
before the next line is read.

| Line | When |
| --- | --- |
| `ok RESULT` | code 0 |
| `fail syntax` | code 1, or a line longer than a command, which is never sent |
| `fail limit` | code 2 |
| `fail invalid` | reply `INVALID` |
| `info timeout` | no answer 5 s after the line was read |
| `info clients` | reply `LIMIT`: the group takes no more clients |
| `info stale` | reply `STALE_REQUEST` |

After an `info` line the process exits with status 1. At the end of its input
it exits 0, and with wrong arguments 2.

`LIMIT` is `info` because the request says so. The draft's reason, an open
problem about deposed primaries, no longer holds: the core now confirms its
view first, the record is gone, and nothing may cite it.

A retry never shares a connection with an attempt that is still unanswered:
the client closes that connection and opens another. So a server has at most
one request per connection.

The bytes between client and server are the implementer's. A frame whose
length is out of bounds ends the connection.

## 5. `examples/kv-loopback`

```text
kv-loopback [PROGRAM]
```

PROGRAM is `./examples/kv` by default, so it runs from a build directory. The
nodes have three addresses of their own in 127.0.0.0/8, drawn at random for
each run, so that two runs don't meet. Status 0 when all is right, 77 when a
server says 77, else 1. On a failure it prints the servers' logs.

## 6. `tests/jepsen/cluster`

```text
tests/jepsen/cluster COMMAND [ARGUMENT...]
```

It runs COMMAND in an outer network, mount and PID namespace and exits with
its status. Run as root it makes just those; run by another user it makes a
user namespace too. Where the system refuses that, it says in one line to use
`sudo` and exits 77 without running COMMAND. It exits 1 when its own set-up
fails, and 2 for no COMMAND or one that starts with `-`.

GitHub's runner refuses the user namespace, so there the script runs under
`sudo`: COMMAND is the host's root, in the environment that `sudo` passes on.
The job never relies on a variable getting through: what COMMAND needs (`PATH`,
`JAVA_HOME`, `HOME`, `ASAN_OPTIONS`, `UBSAN_OPTIONS`) is set inside, or given
as an absolute path or an argument. The job's `CLUSTER` variable holds the form
to use, `tests/jepsen/cluster` or `sudo tests/jepsen/cluster`, relative to the
checkout's root.

A signal that ends the script ends COMMAND and all its processes with SIGKILL,
at once. So whatever stops the servers with SIGTERM runs inside COMMAND.

COMMAND has a new, empty `/dev/shm` of its own, which holds the directory of
`VSR_NETNS` and is gone with COMMAND: nothing to be kept goes there. The rest
of the file system is the host's.

| Name | Address | Where |
| --- | --- | --- |
| bridge | 10.77.0.254/24 | outer namespace, where COMMAND runs |
| `n1` | 10.77.0.1/24 | its own network namespace |
| `n2` | 10.77.0.2/24 | its own network namespace |
| `n3` | 10.77.0.3/24 | its own network namespace |

`VSR_NETNS` in COMMAND's environment names a directory with the files `n1`,
`n2` and `n3`: `nsenter --net="$VSR_NETNS/n1" PROGRAM` runs PROGRAM on node 1.
Each namespace has its loopback interface up.

When COMMAND ends, however it ends, so does every process started in there,
and the host has no interface, namespace, mount, file or process of it left.

In the namespaces a server's peer port is 7000 and its client port 7100.

## 7. The Jepsen test

Its code is cut once three servers have answered one client in namespaces on
the runner.

**The command**, run in `tests/jepsen` inside `cluster`:

| Option | Default | Meaning |
| --- | --- | --- |
| `--kv PATH` | none, required | the program |
| `--time-limit N` | 30 | seconds of load |
| `--rate N` | 200 | transactions a second, at most, over all clients |
| `--min-ok N` | 1000 | fewer `:ok` transactions than this fail the run |

Status 0 for a valid run, else not 0.

**Nodes** are `n1`, `n2`, `n3` of section 6. The remote runs a node's command
with `nsenter --net="$VSR_NETNS/<node>"`. It can copy files on the one file
system they all share, as the protocol asks, but nothing calls or tests that.

**Needs.** Java 21 or later, Leiningen, and Graphviz: without `dot` Elle's
verdict on a cycle is `:unknown` and not false. The run fails either way.

**Servers.** Each run gives every server a new empty directory. A server
writes its stderr and its exit status straight into the run's directory under
`store/`, one pair per node. Set-up ends when every node's server takes
connections and a `kv client` gets an `ok`: two servers are enough for that
answer, so it alone would hide a third that failed at its start.
At the end a server that is no longer running is noted as dead before its
stop; the others get SIGTERM, and are waited for within a bound. All of that is
over before the checker runs, since it judges it.

**Clients.** One `kv client` per Jepsen client, started in the outer namespace
with the three client addresses, its stderr kept like a server's. An append
`[:append k v]` is `append k v`, a read `[:r k nil]` is `get k`. `ok`, `fail`
and `info` become the types of the same names, with the reason as `:error`. A
client that ends or stays silent for 10 s is `:info`. After an `:info` Jepsen
opens a client again, which is a new process and so a new incarnation.

**Load.** Elle's list-append generator: 1 to 4 operations a transaction, at
most 32 writes per key (below the 50 of section 2), ten clients. At 200 a
second for 30 s a run makes about 6,000 transactions, far below the 60,000
that a log holds and the 4096 keys.

**The check.** A run is valid when every part is:

| Part | Valid when |
| --- | --- |
| `:elle` | the history is strictly serializable for list-append |
| `:outcomes` | no client operation is `:fail` or `:info`, and at least `--min-ok` are `:ok`; it counts all three |
| `:servers` | every server ran until its SIGTERM and then exited 0, and no log of a server or a client holds a sanitizer's report |

`lein test` needs no namespace, no service and no network once the packages
are there. It gives the same checker written histories and expects: one good
history valid, with an empty read in it; a lost append, a doubled append and a
stale read each refused by `:elle`; a `:fail`, an `:info` and too few `:ok`
each refused by `:outcomes`; a dead server, a status other than 0 and a
sanitizer's report each refused by `:servers`.
