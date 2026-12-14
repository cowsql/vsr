# A simulated ephemeral bind loops forever when every port is taken

Kind: bug
Affects: `src/sim/net.c`

`ephemeral` in `src/sim/net.c` picks the port for a `BIND` to port 0 and
for a `LISTEN` on an unbound `AF_INET` socket. It counts from the node's
next port, wrapping from 65535 to 40000, and skips each port a bound
socket of the node holds. It has no exit when all 25536 ports from 40000
to 65535 are held: `submit_and_wait` never returns, and the harness hangs
instead of failing.

Linux answers such a bind with `-EADDRINUSE`. No test or harness binds
that many sockets on one node.

It closes when the search stops after one full turn and the record
completes `-EADDRINUSE`.
