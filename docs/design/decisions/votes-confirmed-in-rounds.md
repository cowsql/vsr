# A new primary confirms every vote in a round of its own

Governs: `src/transition.c`

A START_VIEW_CHANGE carries its sender's nonce. Once the primary of a new view
holds calls from `q` members, it draws a fresh nonce, calls again with it, and
counts only the DO_VIEW_CHANGEs that echo it and come from the run whose call it
holds. A call from a further member, or from another run of one it holds, starts
the round again. Nothing about it is stored.

Why: a member can vote, crash, lose its state, recover into a lower view and
help commit there, all before its vote arrives. Counting that vote selected a
history without the committed entry. A round proves that `q` members were in
the new view at the moment its nonce was drawn, for any `n` and `f`, and that
one fact carries the argument for acknowledgments, reads, promises and
coverage too (docs/protocol.md "Messages from before a crash"). It costs one
round trip for each view change, after a timeout many times longer. It asks for
no member that the new primary doesn't need anyway to commit.

The call and the vote already travel in these directions, so the round needs no
new message: START_VIEW_CHANGE takes the body of READ_PROBE, and
DO_VIEW_CHANGE that of RECOVERY_RESPONSE. A backup can't tell a nonce drawn
before the primary held `q` calls, so it may send a vote that doesn't count.

Rejected:

- A crash vector: a counter of restarts for each member, carried by votes and
  compared across them. A member would have to learn its counter from `q`
  others and make `q` others record the next one before it takes part, a
  second round trip in every recovery. The counters would need a place in the
  hard state and a rule for each change of membership. All that would save one
  round trip in a view change, which is rare.
- Remembering at the primary which runs it has seen. Incarnations are random,
  so of two runs it can't tell the later. With five members it may also never
  have heard of a restart that another voter answered.
- One nonce, drawn when the primary enters the view. With `q = 2` it is enough.
  With `q = 3` a voter can confirm, crash, recover below the view from the three
  others, and commit there before the last of them votes.
- Leaving out the second trip when `q = 2`. Groups of three would save one round
  trip for each view change, at the price of a second rule to prove and test.
