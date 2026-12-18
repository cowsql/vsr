# A member that crashes before its tail moved waits for ever to move it

Kind: bug
Affects: `src/protocol.c`

How it shows: a member short of room replaces a stale entry. It stores the
TRUNCATE alone (decisions/transfer-keeps-suffix), still holds uncommitted entries
below it, and crashes before they have moved. After the restart it stays
VIEW_CHANGE with room 0 and stores nothing. If the group needs it, every request
is answered `BUSY` until the members away are back.

Replay: `replaced_after_tail(VSR_DURABLE, true, 1)` in
`tests/integration/full_log.c`, which `main` doesn't run. The log takes 32 records
and holds three entries that the primary has too. The member stops while the first
of the move's two pieces waits to be written, and 40 view timeouts after the
restart it has stored nothing.

Why it happens: only a move gives the member room. A move is due after a TRUNCATE
without entries, or 8 STOREs after the last one that stored an entry or after the
start (decisions/uncommitted-tail-moves). What the core remembers of the TRUNCATE
is lost with the crash, and a transfer without room stores nothing, so the 8 STOREs
never come. A stale entry alone in the log has no such window: the TRUNCATE
leaves nothing that has to move.

What would close it: a move that is due once after a start too, under the other
conditions of `move_due`. Tried in that test, the group goes on after a crash at
either piece, in both durability modes. Its cost: a move that is cut short frees
nothing. With a restart each time the second piece waited, every round used two
records, and the 14th passed the 32, which in a real store is a STORE that fails
and fences the member. So the decision's "since the start" has to change with it,
and say how many such crashes the reserve pays for. `main` then runs the test with
`crash` 1 and 2.
