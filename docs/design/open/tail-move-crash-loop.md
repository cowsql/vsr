# Crashes that each cut a tail's move short use up the log

Kind: gap
Affects: `src/protocol.c`

A starved replica moves its uncommitted tail once after each start
(decisions/uncommitted-tail-moves). If the tail takes more than one STORE, a
crash can come between two of them. The last entries then still hold their old
slots and every later one, so the pieces already stored free nothing, and the
next start begins the move anew.

Each such round uses up the records of the pieces it stored. One move that ends
frees them all. Without one, enough crashes in a row, each inside a move, fill
the log: the next STORE needs a slot that isn't there, which fails the store and
fences the member (decisions/freeing-floor). A later start has no more room, so
the member then stays out unless the log may grow (`max_segments`).

In the core's in-memory host, with a log of 32 records and a tail of two pieces,
this took 14 moves. That the io_uring host's store then stays full over later
starts is read in the code, not run. A tail that fits one STORE isn't affected: its move ends with
that STORE. No committed entry is lost, since a move only adds records.

To close it: let a recovery tell the core which entries of the tail were stored
again, so that a move goes on where the crash cut it. The store knows the
sequence of each entry's record, but `vsr_recovered` doesn't carry it.
