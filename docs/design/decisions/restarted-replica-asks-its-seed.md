# A restarted replica asks its seed for the way to the group

Governs: `src/transition.c`

The host starts a replica again with a seed that names at least one current member of
the group (`docs/vsr-api.md` "Initialization"). While the replica's own epoch is
older than its seed's, it asks the members of the seed in turn, one each `retry_ns`,
with the GET_STATE that discovery uses. A member of a later epoch answers with
NEW_EPOCH, which the replica takes from any member of its seed. It stops asking once
its epoch has reached the seed's.

This runs beside whatever else the replica does, in every state but STARTING,
RETIRED and FAILED. An answer of the replica's own epoch matches no discovery of its
own and is dropped.

A running replica can fall so far behind that every member it knows has left. It
can't find the group by itself; the host starts it again with such a seed.

Why:

- Without a store the seed is all that a replica knows, so discovery asks it. With one
  the replica asked only the groups of its store. All of those may have retired, or be
  gone with their machines, while it was down. The group's own messages don't help,
  since they come from senders that it doesn't know.
- A member in VIEW_CHANGE or RECOVERING is as lost as a learner that warms up, and each
  asks in a round of its own. One question beside them serves all.
- The seed's epoch says when the seed is of use. One that isn't newer than the store
  names nobody who could tell more than the store's own groups: a member is never
  admitted twice, so a current member that an older group names is in every group
  since.

Rejected:

- Retired members that go on redirecting. It works only as long as their machines
  run, and the reason to remove a member is often that its machine is going away.
- Taking the group from a sender that the replica doesn't know. Who may report a later
  epoch is part of the trust model (docs/protocol.md "Epoch handoff and witnesses").
- Taking the seed's membership as the configuration. It is a hint without a boundary or
  a predecessor, and the store is authoritative.
