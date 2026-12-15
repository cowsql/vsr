# The simulation refuses AF_INET6 sockets

Kind: gap
Affects: `src/sim/net.c`

The real host takes raw socket addresses of the `AF_INET`, `AF_INET6` and
`AF_UNIX` families (decisions/raw-socket-addresses). The simulation's SOCKET
accepts only `AF_INET` and `AF_UNIX`, and refuses `AF_INET6` with
`-EAFNOSUPPORT` (`start_socket`). A node or listen address of that family
therefore fails over the simulation, and no simulated run covers the engine
with one.

To close it: have the simulation accept `AF_INET6` sockets, and bind,
connect and accept their addresses as it does `AF_INET` ones.
