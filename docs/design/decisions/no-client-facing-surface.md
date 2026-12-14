# The library has no client-facing surface

Governs: `include/vsr-io.h`, `src/io/link.c`
Formerly: io-design 12

The application owns its client protocol and its client sockets, and the
library never sees a client. Submission is local: REQUEST, CLIENT_QUERY,
READ, CHECKPOINT and STOP events go in under application-owned leases, and
REPLY, READ_READY and RELEASE of those leases come back out. Administrative
requests such as RECONFIGURE and CHECK_EPOCH use the same path from whatever
admin surface the application builds. A read is a local event with the
application's cookie, and query payloads never touch the library. Library
authentication covers exactly two things, peer links and bulk streams. In the
virtual cluster a simulated client submits to a node's local API directly,
with the harness adding latency if a scenario wants it.

Why: the application owns its client protocol, so a client surface in the
library would duplicate it and constrain it.

Rejected: a client listener, a client wire format, per-principal flags, and a
generic client node type for the simulation. Each served a client protocol
the library does not own; a library-carried query payload and read-result
event went with them.
