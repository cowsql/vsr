# A member that called a view nobody joined never recovers from its group

Kind: bug
Affects: `src/transition.c`

Replay: `./tests/fuzzy/iocluster 29 1 200 quiet 268`, which fails I6. Seed 79
ends alike, with five members.

How it shows: under `VSR_REPLICATED`, member 2 stays RECOVERING in view 1 for
good, while the two others are NORMAL in view 0, answer every request and have
no reason to leave that view. With `f = 1`, the group can then lose no other
member.

Why it happens:

1. A member that is cut off from its group raises its view by one and stores it
   (decisions/view-called-by-quorum). It crashes before it is back.
2. It starts again RECOVERING, in the view it stored.
3. Every member answers its RECOVERY from the group's lower view, and
   `receive_recovery_response` drops an answer with
   `message->view < v->status.view`. No answer ever counts, and a recovering
   member calls no view of its own.

docs/protocol.md "Restart and persistence" calls the view of a recovering member
unvalidated pre-crash metadata, yet here it decides which answers count. In
seed 29 member 2 is crashed and started again several times; no start helps,
since the stored view stays.

What would close it: a recovering member that counts the answers of a quorum
from a view below its own, or that makes its peers move to its view or past it.
The first must keep what the stored view protects: the member may have called
that view, or voted in it, and must not take part in a lower one while a vote of
its own could still count (decisions/votes-confirmed-in-rounds says why a
confirmed round covers that). The regression test isolates a member until it
calls a view, crashes it, heals the group and starts it again.
