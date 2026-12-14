# A per-node link status query reports the link toward each node

Governs: `src/io/link.c`, `include/vsr-io.h`
Formerly: 28

`vsr_io_node_status` reports, for one node, the state of its links
(linked, pending or unlinked), how many are established, since when the
node has had an established link, when a frame was last received from the
node, the next dial deadline while it is unlinked, and the last error. The
state and the count cover the node's links of every purpose, stream links
included.

The last received time moves on a HELLO, a delivered MESSAGE and a stream
frame. A MESSAGE the link module drops leaves it alone
(decisions/message-refusals), but one whose body the engine rejects still
moves it, as does a refused stream frame
(open/link-rejected-message-received-time).

Why: role management and the answers to cluster status queries need link
state. With the query, the application need not poll its peers through its
own protocol to learn it.

Rejected: aggregate statistics only, which cannot say which node is
unreachable or since when.
