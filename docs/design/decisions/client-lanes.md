# A lane is one long-lived incarnation; a client may hold several

Governs: `include/vsr-client.h`, `src/client/client.c`
Formerly: io-design 20

The protocol allows one outstanding request per incarnation and answers BUSY
to a second, so one identity is strictly sequential, one commit round trip at
a time. A lane is one long-lived incarnation with its own request counter. A
client holding several lanes keeps several requests in flight, ordered within
a lane and unordered across lanes. Lanes live as long as the client process,
never one per request. One lane per connection is the expected use; the
bookkeeping holds up to `lanes` (`struct vsr_client_options`).

Why: one lane matches a database connection running one statement at a time,
and pipelining needs lanes. Because the cluster retains every incarnation
forever (decisions/remote-owned-client-identities), lanes must be few and
long-lived.

Rejected: per-request incarnations. The retention rule forbids them in
practice: every request would add a client record that is never deleted.
