# An executed reply is decided again after a restoration, and routes wait until one is safe

Governs: `src/protocol.c`

A route in REPLY whose reply is EXECUTED checks the history generation
before it emits. If a restoration has changed the generation since the
route's loads, the route starts again from CLIENT and reloads the client's
completed record from the restored revision. While any store transaction that
replaces the indexed client base (a RESTORE, recorded in the transaction
scoreboard) is emitted but not yet safe, the route holds its executed reply,
and no route issues a CLIENT or REQUEST load. Replies that are not EXECUTED
are emitted at once.

Why: RESTORE replaces the indexed client base with a checkpoint's. A record
loaded from the previous revision may name a request the restored base has
superseded, so a reply decided from it is no longer backed by a stored
record. The host may execute the reply after a RESTORE submitted before it.
The generation changes only when the RESTORE is published, which waits until
it is safe. In durable mode that is later than its STORE's completion, so
the reply waits for safety, not for storage. Loads and decisions already
re-check the generation; the comment on the REPLY case in `routes_poll`
extends that to decided replies, and `tests/regression/reply_restore.c`
reproduces a replica that otherwise replies EXECUTED from a revision that no
longer backs it.

A load issued in the same window would read the restored base once it is
stored, and could return a record above the safe commitment, which a route
treats as inconsistent storage. Holding the load keeps that check exact, and
loses nothing: the publication starts every loading route again from CLIENT.
`tests/regression/restore_client_load.c` pins both holds.

Rejected:

- Re-validating loads and decisions only. A reply decided before the
  restoration and emitted after it escapes both checks.
- Checking a loaded record against the commitment of the stored revision it
  names. It needs a second commitment frontier, to accept a record that the
  publication discards.
