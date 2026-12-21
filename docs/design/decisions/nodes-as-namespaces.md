# A test's nodes are network namespaces on one host

Governs: `tests/jepsen/cluster`, `.github/workflows/jepsen-job.yml`

A test that needs real processes on a real network gets its three nodes from
`tests/jepsen/cluster`. Each node is a network namespace with its own address,
linked to a bridge in an outer network, mount and PID namespace, where the
test's own process runs. There are no machines, no SSH and no containers.

- Run by a user, the script makes a user namespace first and needs no
  privileges. Where the system refuses that, it exits 77 and asks for `sudo`.
  It never calls `sudo` itself.
- Everything lives in the namespaces: the interfaces, the files that name the
  nodes, on a tmpfs mounted in there, and the processes. The kernel removes
  it all with the last process, so no cleanup code exists.
- The first process of the PID namespace is the script's child and gets
  SIGKILL when the script dies. Its death ends every other process in there.

Why: the servers under test are ordinary processes, and what a node needs to
be is an address that others reach over a link. Namespaces give that on any
Linux host in a fraction of a second, so one script serves a workstation and
CI's runner. The kernel's own removal also covers a script that gets SIGKILL,
which no handler can.

Rejected:

- Virtual machines, or hosts reached over SSH: slow to start, with images and
  keys to keep, and nothing here tests a node's kernel or disk.
- Docker: a daemon and images to keep, for the same namespaces.
- Servers on loopback ports of one namespace: the nodes have no links of
  their own, so nothing between two of them can be cut.
- `ip netns`: it keeps its names under `/run/netns` on the host, which a user
  can't write and a killed script leaves behind.
- A trap that removes what was made: it doesn't run after SIGKILL, and each
  thing made needs its own undoing.
- `unshare --fork --kill-child`: while its child runs it holds back a SIGTERM
  sent to the script, so the shell that `unshare` becomes forks the child.
- `sudo` only: a user whose system allows user namespaces needs no root.
