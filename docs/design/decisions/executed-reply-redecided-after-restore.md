# An executed reply is decided again after a restoration and held while one is outstanding

Governs: `src/protocol.c`

A route in REPLY whose reply is EXECUTED checks the history generation
before it emits. If a restoration has changed the generation since the
route's loads, the route starts again from CLIENT and reloads the client's
completed record from the restored revision. While any outstanding store
transaction replaces the indexed client base (a RESTORE, recorded in the
transaction scoreboard), the route holds its executed reply. Replies that
are not EXECUTED are emitted at once.

Why: RESTORE replaces the indexed client base with a checkpoint's. A record
loaded from the previous revision may name a request the restored base has
superseded, so a reply decided from it is no longer backed by a stored
record. The host may execute the reply after a RESTORE submitted before it,
so the reply waits until no such store is outstanding. Loads and decisions
already re-check the generation; the comment on the REPLY case in
`routes_poll` extends that to decided replies, and
`tests/regression/reply_restore.c` reproduces a replica that otherwise
replies EXECUTED from a revision that no longer backs it.

Rejected: re-validating loads and decisions only. A reply decided before
the restoration and emitted after it escaped both checks.
