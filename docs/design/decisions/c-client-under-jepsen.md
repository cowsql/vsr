# Jepsen drives a C client, one process for each of its clients

Governs: `tests/jepsen/src/vsr/kv/client.clj`, `examples/kv-client.c`

A Jepsen client is a process, `kv client`, which is built on
`include/vsr-client.h`. Jepsen writes a transaction to its stdin as a line and
reads the answer, a line, from its stdout. The Clojure code knows that text and
nothing of the protocol: no replica, view, incarnation, request number, retry or
redirect.

- The first word of an answer is the type of the operation's completion: `ok`,
  `fail` for what certainly didn't execute, and `info` for what may have.
- After an `info` the process ends, and Jepsen opens a client anew. A process
  draws its incarnation once, so the new one is a new client of the group, as
  Jepsen's model of a crashed client wants it.
- A Jepsen client that closes ends its process and waits for it.

Why: the client's side of the protocol decides what an answer means, and whether
a request sent twice executes once. An application does that with
`vsr-client.h`, so the test has to go through it: then a fault of the header or
of the service's use of it shows in the history. A process is also what dies and
restarts in an application, so a later test can kill one. Lines of text need no
library on either side, and a person can type them.

Rejected:

- A client in Clojure: a second implementation of retries, redirects and
  incarnations. The test would check that one, and its faults would pass for
  the library's.
- A binding of `vsr-client.h` in Jepsen's process, through JNI or Java's
  foreign functions: the sockets and timers around the header would still be
  Clojure, a crash would take Jepsen with it, and the sanitizers' runtime
  doesn't load into a JVM that runs already.
- One process for all clients, with their transactions tagged: they would share
  its fate, and the process would need a concurrency that no application asks
  for.
