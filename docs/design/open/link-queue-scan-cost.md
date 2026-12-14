# A node's send queue is scanned linearly

Kind: question
Affects: `src/io/link.c`

`node_queue_ready` walks the node's whole queue at every peer link's send
completion and NOTIF, and at every review of the node's carrier.
`node_queue_unstarted` walks it at every build to find the first message
not yet on the wire, and when a SEND finds the queue full.
`node_queue_remove` shifts the entries behind the removed one. All are
O(`link_queue`). That is cheap
while queues stay small, as the limits intend, but it grows with a deep
queue.

Still to choose: whether to keep the scans, or track the first unstarted
and the first retiring position so these become O(1). The choice depends
on how deep `link_queue` is configured in practice.
