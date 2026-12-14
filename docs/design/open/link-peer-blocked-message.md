# A peer link whose MESSAGE has no region retries at every poll

Kind: question
Affects: `src/io/link.c`, `src/io/link.h`

A MESSAGE whose replica has no free region stays in the link's partial run.
The link sets `retry`, and while any link has it set (`retries_due`),
every `vsr_io_links_poll` scans the link table and calls `link_drain` on
each link that has `retry` set. This is a bounded busy retry, O(links) per
poll, for as long as the replica holds its regions.

Meanwhile the link keeps receiving. Up to `VSR_IO_LINK_HELD` (8) further
runs are held, one slab each, and a ninth closes the link with `-ENOBUFS`
(decisions/held-runs). The bound of 8 was a judgement call. Its table is
not sized by it: every link, peer links included, has
`max(VSR_IO_LINK_HELD, slabs)` held entries of 12 bytes, sized for a paused
stream link. A stream link instead pauses its receive when blocked
(decisions/paused-stream-receive).

Still to choose: whether a peer link should pause like a stream link, and
be woken by a region's release instead of being polled. The other option is
to keep the poll and the fixed bound, as now.
