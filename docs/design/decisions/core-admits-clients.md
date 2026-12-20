# The primary's core admits clients, and the table has place for two histories

Governs: `src/io/store.c`, `src/io/store.h`, `src/io/loop.c`, `include/vsr-io.h`, `tests/unit/engine.c`, `tests/unit/store.c`
Formerly: 27, 44

`max_clients` limits the client incarnations of the whole group. The store tells
the core how many more it takes, and the primary's core answers
`VSR_REPLY_LIMIT` to a request of a new one past that
(decisions/host-reports-room). `vsr_io_submit` asks nothing about clients: it
takes the request like any other, on every replica.

- **The number** is `max_clients` less the entries of the client table. While a
  STORE with entries is held there is none, and the core goes on counting itself.
- **What the log brings always has a place.** The table takes twice
  `max_clients` entries.
- **Completed clients never pass `max_clients`.** A STORE, a
  checkpoint's file or a recovery with more is refused: it comes from a replica
  with another limit. Clients known only from a retained request may pass it, and
  a capture doesn't list them.

Why:

- The limit is there because the contract never forgets a client. A replica that
  fenced once its table is full would be a time bomb under connection churn.
- Only the primary decides what the log holds. Its count bounds each history to
  `max_clients`, and a replica holds two at the most: its own suffix that never
  committed, and the history that replaces it, which a RESTORE's file can bring
  while the suffix is still there.
- The core knows which of its proposals are new clients' and not yet stored, so
  it needs no table and the host no mark.
- A backup's own clients take no place: its core answers `NOT_PRIMARY`.

Rejected:

- Admission in `vsr_io_submit`, with `ELIMIT` for the caller to answer and a flag
  in the client table for a client on its way. Any replica admits there, so a
  backup's admissions took the places of clients its log then brought, and a
  healthy replica fenced.
- A flag that a `BUSY` reply ends: the request that made the client busy is still
  in the core, and its APPEND finds the place gone.
- A flag that survives a `BUSY` reply. It needs a rule for the clients that never
  come back. The core's count needs none.
- A separate set of clients on their way, or a count of REQUESTs per client. The
  first must agree with the table, and a retry that the core merges into a
  pending request gets no REPLY, so the second leaks.
- `max_clients` entries in the table, and a fence when the log brings more: a
  replica whose suffix is replaced holds more for a while, with nothing wrong.
