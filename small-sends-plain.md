# Small sends go plain, so a SEND completes without waiting for the peer's ACK

## What it is for

A lone kv client waits one heartbeat per request (50 ms at kv's 50 ms
heartbeat, 20 ms at 20 ms). This change brings it to below a millisecond on
loopback, for every application with few requests in flight.

## The cause

The rule in `decisions/send-flag-rule` sends every send whose vectors are
all in the pool as `SEND_ZERO_COPY | FIXED_BUFFER`, whatever its size.
Encoded messages and frame headers are in the pool, so every PREPARE,
PREPARE_OK and COMMIT is a zero-copy send. The engine completes the SEND op
at the NOTIF (`link.c`, the send-side comment). The kernel posts a TCP
zero-copy send's NOTIF only once the peer has ACKed the bytes. The peer
delays that ACK (about 40 ms on Linux) or sends it with its next segment.

The core keeps one SEND in flight per peer (`network_poll`, the `sending`
flag). So:

- the backup's PREPARE_OK waits for the NOTIF of its previous PREPARE_OK;
- that NOTIF waits for the primary's ACK;
- the primary's next send to that backup is blocked on its own NOTIF.

Each side waits for the other until the delayed-ACK timer fires, or until a
heartbeat sends a message that carries the ACK.

Measured on the old kv (09c4403), 3 servers on loopback, one client,
sequential `append`s:

- 50 ms heartbeat: about 50 ms each in one run; in others a repeating cycle
  of about 40, 4, 5 and 1 ms, which adds up to one heartbeat per four
  requests.
- 20 ms heartbeat: about 20 ms each.
- The scratch build sent small sends as plain copies and nothing else changed: 0.6–1.0 ms, median 0.7 ms.

A step trace put the whole wait between a backup's SEND op and its
completion: the bytes reached the primary at once, and the COMPLETE came
41 ms later. In the simulation the same flow takes 0.07–0.2 ms at any heartbeat: the
simulated NOTIF doesn't wait for an ACK. `main` (950999d) has the same rule
in `link_send_flags`.

## What changes

- **The send flag rule (`src/io/link.c` `link_send_flags`).** A send is
  zero-copy only when its total bytes reach `zero_copy_bytes`, wherever its
  vectors are. `FIXED_BUFFER` is used only on such a send, when all its vectors
  are in the pool. Below the threshold, a send is a plain `VECTORED` send: the
  kernel copies it, and its one completion ends the op. A link whose zero-copy
  was refused still sends plain.
- **The simulation (`src/sim/`).** A zero-copy send on a TCP stream gets its
  NOTIF when the peer would ACK: when the peer's next segment on that
  connection arrives, or a delayed-ACK time after the bytes arrived, whichever
  is first. That way the simulation shows what the kernel does.
- **A regression test.** In virtual time: three replicas, one request at a
  time, with kv's options. Each reply comes well under a heartbeat. Before
  the engine fix, under the new NOTIF model, this test fails.
- **Documents.** Update `decisions/send-flag-rule` (the rule, and why: a small
  zero-copy send costs an ACK round trip under one-in-flight-per-peer),
  `decisions/send-memory-and-lent-slabs`, the send flag rule comments in
  `include/vsr-io.h` (around `zero_copy_bytes` and the slab and stream
  sections), and `docs/design/io/link.md`.

Unchanged: the core, one kernel send in flight per link, the NOTIF rule for
zero-copy sends (the op completes when the buffers are no longer read), and
buffer ownership.

## How to check each part

- `tests/unit/link.c` and `tests/integration/executor_conformance`:
  - plain and zero-copy sends still complete under their own rules;
  - an `AF_UNIX` link still falls back.
- The new regression test passes, and fails with the old rule.
- kv on loopback, one client: requests take about 1 ms, not one heartbeat.

## Settled

- **Large sends in both directions.** Messages of at least
  `zero_copy_bytes` still wait for an ACK. A PREPARE's ACK rides on the
  small, plain PREPARE_OK, so the usual flow doesn't stall. Two large sends
  that each wait for the other's ACK still could. This goal leaves that
  alone. If the new simulation model shows such a case, record it in
  `docs/design/open/`.
- **The delayed-ACK time in the simulation.** 40 ms, Linux's minimum, as a
  world parameter.

## Open questions

None.
