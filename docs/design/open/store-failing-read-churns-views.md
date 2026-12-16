# A member whose cold reads fail for long keeps the whole group changing views

Kind: gap
Affects: `src/io/store.c`, `src/protocol.c`

A cold read that fails for a reason that can pass is made again without
limit (decisions/store-waits-for-disk), and every LOAD behind it waits. So
does everything in the core that needs one:

- a primary takes no request, since it loads the client's record for each;
- a primary sends nothing to a peer whose next PREPARE it still loads, not
  even a COMMIT as heartbeat (`network_poll`), so that peer starts a view
  change after its view timeout;
- in a view change that needs an entry of its log the member never gets to
  `NORMAL`. At each view timeout it goes to the next view, and the others
  follow it.

With three members, one lagging backup and a primary whose reads all fail, the
group then changes views for as long as the disk fails. The other two, whose
disks work, are `NORMAL` for about a view timeout at a time, and each change
stores a hard state, so without checkpoints the log fills up. A read that
hangs does the same.

To close it: answer the LOADs whose records are in the ring while a cold read
is out or waits, send the heartbeat to a peer whose entries are being loaded,
and let a member that can't read stay in its view.
