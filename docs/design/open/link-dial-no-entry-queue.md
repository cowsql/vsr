# A dial that finds no free link entry leaves the node's messages waiting

Kind: bug
Affects: `src/io/link.c`

`node_dial` takes a link entry for a due node with an address. When the
link table is full it calls `node_backoff` with `-ENFILE` and
`node_want_dial`. That counts the attempt and arms the DIAL deadline, but
no link closes, so `node_queue_review` never runs. The node has no carrier
and no pending peer link, so it is unlinked (`vsr_io_node_status` reports
UNLINKED). Its unstarted messages still wait in the queue.

The DIAL deadline's handler drops the unstarted messages only for a
caller-dialed node (`!has_address`). A node with an address is dialed
again, and while the table stays full every attempt ends the same way. The
core gets no RETRY for those SENDs until a later dial's link fails through
`link_close`, a carrier is established, or new SENDs fill the queue and
evict them one by one.

This contradicts the rule that `src/io/link.h` and
`docs/design/io/link.md` give: a SEND completes with RETRY once its node is
unlinked, after a failed dial included.

To close it: review the node's queue after a dial that found no entry, as
after a failed dial's link (`node_queue_review` with the unchanged
carrier, or `node_queue_drop` of the unstarted messages). Then test that a
SEND to an addressed node completes RETRY when the link table is full.
