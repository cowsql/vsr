# A dial's CONNECT has no timeout of its own

Kind: gap
Affects: `src/io/link.c`

The handshake timeout (`handshake_timeout_ns`) is armed only when a link
starts its handshake, after the `CONNECT` completes. A dialed link in
CONNECTING has no deadline. A `CONNECT` to a host that drops SYNs lasts
the kernel's SYN retries, about two minutes with Linux defaults.

Meanwhile the link counts as a pending peer dial for its node. The node is
not redialed, its SEND ops stay queued instead of completing RETRY, and
`vsr_io_node_status` reports it PENDING. Only the kernel's own failure, or
a revoke, an address change, `vsr_io_node_clear` or shutdown, ends the
dial. The teardown then cancels the `CONNECT`
(decisions/closing-link-cancels). The simulation fails a partitioned
`CONNECT` after its own `connect_timeout_ns`, so simulated runs do not
show the wait.

To close it: arm the link's deadline at the dial too, with the handshake
timeout or a connect timeout of its own, and close a link still
CONNECTING at it with `-ETIMEDOUT`.
