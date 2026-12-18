# A member whose cold reads fail for long keeps the whole group changing views

Kind: gap
Affects: `src/io/store.c`, `src/protocol.c`, `src/transition.c`

A cold read that fails for a reason that can pass is made again without
limit (decisions/store-waits-for-disk), and every cold LOAD behind it waits;
one whose records are in the ring is answered meanwhile
(decisions/hot-loads-pass-cold-reads). So does everything in the core that
needs a cold one:

- a primary takes no request whose client's record left the ring, since it
  loads that record for each;
- a primary sends nothing to a peer whose next PREPARE it still reads, not
  even a COMMIT as heartbeat (`network_poll`), so that peer starts a view
  change after its view timeout;
- in a view change that needs an entry of its log the member never gets to
  `NORMAL`;
- once its LOADs hold all that a message could take, the member admits none.
  The `transfers` server slots go first, though a fetch that finds none is
  dropped (decisions/messages-dropped-not-refused); the leases that the LOADs
  reserve refuse every message, and everything behind it in the queue waits.

A backup that still hears its primary stays in the view, though it is not
`NORMAL`: the heartbeats renew its election timer
(decisions/transfer-renews-election). The other two then serve. One that admits
no message hears nothing, so no quorum calls for its view: it goes at most one
view on, and the other two settle in one view and serve
(decisions/view-called-by-quorum). A member that hears the others' calls
but never gets to `NORMAL` in a view change that needs its log is in a view a
quorum called for: each such round ends at its timer, the next view's calls
move the others, and the views go on changing while the disk fails. A read that
hangs does the same. `tests/integration/full_disk.c` (`reads`) has such a
member: a primary that can't read drops the fetches of a lagging backup and
hears its calls, and the views change while the third member is away. Once the
third is back, the two others are `NORMAL` in one view and serve, with requests
and without; the case doesn't check that the views stand.

Each of these views stores a hard state, a block at least, on every member:

- The two whose disks work don't fail of that as such: their logs are
  checkpointed and freed. Two logs that fill up with uncommitted entries, of
  which one member lacks some, would block each other. Each member then moves
  its tail to its log's end, which frees the slots behind it, and the one that
  lacks an entry gets room for it (decisions/uncommitted-tail-moves).
- The member that can't read frees nothing. Its captures fail, since they read
  the clients' records. Once its log is full it fails with
  `VSR_FAILURE_STORAGE`. That is the full log of open/store-views-fill-log, and
  later starts fail too.

To close it: send the heartbeat to a peer whose entries are being loaded, and
let a member that can't read stay in its view.
