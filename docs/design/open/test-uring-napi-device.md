# NAPI busy polling is never tested against a device queue

Kind: gap
Affects: `tests/lib/uring_executor.c`, `tests/integration/uring_smoke.c`, `tests/integration/executor_conformance.c`

The `uring-napi` conformance column and the NAPI smoke rings run over
loopback sockets, which carry no NAPI id. They cover the registration and
every path with busy polling on. They do not cover the polling of a real
device queue.

A test with a NIC peer would close it. So would a veth pair in an
unprivileged user and network namespace with GRO turned on through ethtool
or XDP: veth only uses NAPI then.
