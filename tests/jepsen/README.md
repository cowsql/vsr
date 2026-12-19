# Jepsen over the key-value service

A [Jepsen](https://jepsen.io) test of the service in
[examples/](../../examples/README.md). It starts three `kv serve` processes,
each on a node of its own, sends them transactions from ten `kv client`
processes, and checks that the history is strictly serializable. It injects no
faults.

| File | Holds |
| --- | --- |
| `cluster` | a script that makes the nodes, and runs a command among them |
| `project.clj` | the versions of Clojure and Jepsen |
| `src/vsr/kv.clj` | the options, the load and the test |
| `src/vsr/kv/nodes.clj` | the nodes' addresses, and how Jepsen runs a command on one |
| `src/vsr/kv/db.clj` | the servers: start, stop, and what is kept of them |
| `src/vsr/kv/client.clj` | a client: a transaction as a line, and its answer |
| `src/vsr/kv/checker.clj` | what makes a run valid |
| `test/` | tests of the check and of the client's text |

## Run it

It needs Java 21 or later, [Leiningen](https://leiningen.org) and Graphviz,
whose `dot` Elle calls when it has a cycle to draw. First build the service as
[examples/README.md](../../examples/README.md) says. Then, in this directory:

```sh
lein test
```

This checks the checker, and needs neither the service nor the nodes: it gets
written histories and ends of servers, one good run and others with one defect
each, which it must refuse. The first time, Leiningen downloads Jepsen.

```sh
classpath=$(lein classpath)
./cluster "$(command -v java)" -Djava.awt.headless=true \
  -Dclojure.compile.path=/dev/shm/classes -cp "$classpath" \
  clojure.main -m vsr.kv test --kv ../../build/asan/examples/kv
```

This is one run, about a minute with the default options. Where `cluster` needs
`sudo`, put it before `./cluster`. Leiningen stays outside, since nothing in
there reaches the internet, and root has another home without your packages.

| Option | Default | Meaning |
| --- | --- | --- |
| `--kv PATH` | none, required | the program |
| `--time-limit N` | 30 | seconds of load |
| `--rate N` | 200 | transactions a second, at most, over all clients |
| `--min-ok N` | 1000 | fewer `:ok` transactions than this fail the run |

The log of a server is full after some 60,000 transactions, which ends it: keep
the rate times the seconds below that.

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
  all three listen and a client has an answer. After the load, or when the run
  fails, they get SIGTERM and 30 seconds to end.
- **Clients.** `ok`, `fail` and `info` of `kv client` become the operation's
  type. So does its reason, as `:error`. A client that ends or says nothing for
  10 seconds is an `:info`, and a new process takes its place.

A run is valid when all three parts of the check are:

| Part | Valid when |
| --- | --- |
| `:elle` | the history is strictly serializable |
| `:outcomes` | no operation is `:fail` or `:info`, and at least `--min-ok` are `:ok` |
| `:servers` | every server ran until its SIGTERM and then exited 0, and no server or client wrote a sanitizer's report |

## What a run leaves

`store/latest` is the directory of the last run:

| File | Holds |
| --- | --- |
| `results.edn` | the verdict, part by part, and the number of `:ok`, `:fail` and `:info` |
| `history.txt` | every operation's start and end |
| `jepsen.log` | what the run printed |
| `elle/` | the anomalies that Elle found, if any |
| `n1/`, `n2/`, `n3/` | each server's stderr, `server.log`, and exit status, `server.exit` |
| `clients/` | the stderr of each `kv client` |

`server.early` in a node's directory says that the server had ended before its
SIGTERM. The servers' own stores are removed. After a run with `sudo`, `store/`
belongs to root.

No run can be repeated exactly: the order of things is the kernel's.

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

## In CI

The job in `.github/workflows/jepsen.yml` runs every night, by hand, and on pull
requests that change `examples/`, `tests/jepsen/` or the workflow. On GitHub's
runner it:

1. checks `cluster`: the exit statuses, the connections and that nothing is left.
   One step finds out whether the runner needs `sudo`, and the steps after it
   run the script with `$CLUSTER`;
2. builds the service with ASan and UBSan, and tries it with
   `examples/kv-loopback`;
3. runs `lein test`, with Leiningen at a pinned version;
4. runs the test three times with the default options.

The run's artifact `jepsen-store` is an archive of `store/`, also when the job
fails.
