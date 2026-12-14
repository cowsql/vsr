# A per-node link status query reports the link toward each node

Governs: `src/io/link.c`, `include/vsr-io.h`
Formerly: io-design 28

`vsr_io_node_status` reports, for one node, the state of its links
(linked, pending or unlinked), how many are established, since when the
node has had an established link, when a frame was last accepted from the
node, the next dial deadline while it is unlinked, and the last error. Only
an accepted frame moves the last received time
(decisions/message-refusals).

Why: role management and the answers to cluster status queries need link
state. With the query, the application need not poll its peers through its
own protocol to learn it.

Rejected: aggregate statistics only, which cannot say which node is
unreachable or since when.
