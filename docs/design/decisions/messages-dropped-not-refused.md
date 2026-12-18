# A message the core can't act on now is dropped, not refused

Governs: `src/protocol.c`, `src/transition.c`, `src/reads.c`

A MESSAGE the core can't act on now, for want of what only its disk or its
completions free, is consumed and dropped. The sender repeats it on its own
timer. Nothing is refused `VSR_AGAIN` for it.

- **PREPARE.** New entries without a free cache slot (the slot's entry isn't
  stored) are not taken, as entries without room are not: the PREPARE is cut at
  the first such entry and `cut_until` is set, so a later PREPARE or COMMIT past
  the cut is no gap (decisions/dropped-entries-are-no-gap). The primary sends
  them again after `retry_ns` from what the backup acknowledges. A PREPARE from
  the view's primary renews the election timer whether or not it was cut, and
  also when it lies past the cut.
- **GET_STATE and GET_LOG.** With no free server slot, or no offer to make, the
  fetch is dropped; the fetching replica asks again after `retry_ns`.
- **READ_PROBE.** When its READ_ACK can't be emitted the probe is dropped; the
  primary probes again at its `retry_at`.

Why: a host hands over a replica's messages in order. The io_uring host keeps
them in one ring (`replica_step`, `src/io/loop.c`), and a refused head keeps
every message behind it waiting. A backup whose STOREs hang fills its log cache
with entries it can't store; refusing the next PREPARE held the primary's
COMMITs behind it, the backup's election timer expired, and once its disk worked
again its call for the next view removed a healthy primary. A fetch that found no
server slot, or a replica in a handoff that had no offer yet, blocked the
answers that would have freed it. Each of these messages is one the sender
repeats anyway: the primary resends from the acknowledged position, a fetch is
asked again, a probe round re-probes the members that haven't answered. So
dropping loses nothing, and the queue keeps moving.

Rejected:

- Refusing with `VSR_AGAIN` until the slot frees. It is how the core behaved:
  only the replica's own completions lift the refusal, and while they don't,
  everything behind the message waits, the COMMITs that keep its view alive
  included.
- Letting the host skip a refused message and hand over the next. It changes
  the order the core sees messages in and the host contract for every input,
  to work around a refusal the core needn't make.
- Taking the PREPARE's entries into a store-side queue past the cache. The
  cache is the bound on what a backup holds unstored; a second one would only
  move it.
