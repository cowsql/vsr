# The host reports room as two numbers, and the core obeys

Governs: `src/protocol.c`, `include/vsr.h`

Only the host knows how much its store still takes. It tells the core two
numbers, with a ROOM and a CLIENT_ROOM event: how many more entries, and how
many more new clients. The core knows neither bytes nor segments nor the size of
the client table. It takes no entry past the first number, from a request, a
PREPARE or a state transfer, and the primary
answers `LIMIT` to a new client past the second.

- **A number counts beyond every STORE emitted before its event**, completed or
  not. The host counts the STOREs it holds. The core subtracts the entries it
  accepted and has not emitted, which only it knows, and everything it emits
  afterwards. So the host tells a number again after every STORE, even when it
  comes out the same.
- **The core never adds.** A TRUNCATE, a TRIM or a RESTORE raises no number: what
  they free, and when, is the store's to say.
- **Entries already accepted are still stored** when a smaller number comes. They
  were promised to the log, and a view change waits until they are stored.
- **A log slot is marked when its proposal is a new client's.** The marks of the
  unemitted entries are the count, so the core keeps no table of clients.
- **Only a primary counts clients.** A backup takes every client its log brings,
  and can't tell which of them are new. The host does, and its next event says
  so; before a backup can lead, a STORE has completed and that event has come.
- **`LIMIT` answers the new client once the primary has confirmed its view, while
  a request short of entry room waits for room.** A checkpoint frees room for
  entries, and the replica takes one itself
  (decisions/full-log-takes-a-checkpoint). Nothing frees a client's place. The
  answer is final, so a primary that may be deposed first asks a quorum, with the
  probes of a linearizable read ([requests.md](../core/requests.md) "Client
  routes").
- **A host that sends no event sets no limit**, for that number alone.

The io_uring host sends both events: its store keeps back what a checkpoint
needs and reports the rest (decisions/log-room), and the places left of
`max_clients` (decisions/core-admits-clients).

Why: a log that is full can no longer take the checkpoint that would empty it,
so new entries must stop before that, and only the core can stop them: it
proposes them, or takes them from a PREPARE. A host that answers a STORE with an
error fences the replica.

Rejected:

- A reserve that the store enforces by holding STOREs back. Sequences are stored
  in order, so a held STORE also holds the checkpoint's PUBLISH behind it.
- Byte or segment counts in the core. It would repeat the store's arithmetic, and
  a host with another store would have to imitate it.
- A number tied to a store sequence or to a log position. Both sides would have
  to agree on what a TRUNCATE does to it.
- A table of clients in the core. It would grow with the clients ever seen.
- An admission flag for each client in the host (decisions/core-admits-clients).
