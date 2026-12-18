# A network of three nodes on one host

`cluster` runs a command on a network of three nodes, made of Linux
namespaces on this host. It needs no machines, SSH or containers, and leaves
nothing on the host.

```text
tests/jepsen/cluster COMMAND [ARGUMENT...]
```

## What it makes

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

## Try it

From the repository root, a shell in the outer namespace:

```sh
tests/jepsen/cluster sh
```

In that shell, start a listener on node 1 and connect to it from node 2:

```sh
nsenter --net="$VSR_NETNS/n1" python3 -m http.server --bind 10.77.0.1 7000 &
nsenter --net="$VSR_NETNS/n2" python3 -c \
  'import urllib.request; print(urllib.request.urlopen("http://10.77.0.1:7000").status)'
```

It prints 200, or an error when the listener isn't there yet. `exit` ends the
listener too.

## When it needs `sudo`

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

## How it ends

The script exits with COMMAND's status, or with 128 and the signal's number
when a signal ended COMMAND. Its own statuses are:

| Status | Meaning |
| --- | --- |
| 1 | the namespaces or the network couldn't be made; the line before says why |
| 2 | there was no COMMAND, or it starts with `-` |
| 77 | the system doesn't allow user namespaces: use `sudo` |

When COMMAND ends, so does every process it left behind, on every node. A
signal that ends the script, SIGKILL included, ends COMMAND and the rest
at once, with SIGKILL. A program that needs time to stop has to be stopped by
COMMAND.

## In CI

The job in `.github/workflows/jepsen.yml` checks all this on GitHub's runner:
every night, by hand, and on pull requests that change `examples/`,
`tests/jepsen/` or the workflow. Its first step finds out whether the runner
needs `sudo`, and its later steps run the script with `$CLUSTER`.
