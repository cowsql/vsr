# The carrier is the oldest link dialed by the lower node identity

Governs: `src/io/link.c`
Formerly: io-design 41

Several established links to one node are legal. Among a node's
established peer links, the carrier is the link dialed by the lower node
identity, the oldest first; with no link dialed that way, it is the oldest
established peer link. The carrier drains the node's send queue
(decisions/send-flag-rule), and the idle timeout closes the other links.
It closes the carrier too once the node has nothing queued. Stream links
are never carriers and never block a peer dial
(decisions/send-queue-rules); a link bound to a stream is exempt from the
idle close (decisions/stream-links).

When the carrier changes or is lost, the messages on the old link's stream
are retired as decisions/send-queue-rules states.

Why: simultaneous dial is normal, since both ends of a pair may want the
link at once. A rule both ends compute from what they already know needs no
protocol, and both pick the same link.

Rejected: refusing the second connection, which turns a normal
simultaneous dial into a refusal; a tie-break message, which adds protocol
for what a rule both ends compute already settles.
