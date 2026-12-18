# A restarted learner cannot prove that it never voted

Kind: gap
Affects: `src/transition.c`

Replay: `./tests/fuzzy/iocluster 170 1 200 quiet 188`, which fails I6 under
`VSR_DURABLE`. Epoch 5 is {2, 11, 19} with `f` 1. Replicas 11 and 19 both crashed
as learners with nothing durable yet; both stay RECOVERING, and 2, the only NORMAL
member, is one answer short of their quorum of two.

A learner that restarts with RECOVER and no durable state owes a quorum recovery
in the first group that names it, even when no RECONFIGURE ever named it
(decisions/lost-learner-recovers-by-quorum). It is safe, but such learners count
against the new group's `f`: a RECONFIGURE that names more than `f` of them never
finishes its handoff. Under `VSR_REPLICATED` every restart of a learner does
this. The only way out is to start it again with JOIN and an empty store, and
only the operator can know that this is true.

The learner could settle the debt before it is admitted, with the messages of
quorum recovery. Let it ask the members of the epoch `e` it follows, which
doesn't name it, with a fresh nonce. Suppose `q` of them answer in one view, the
primary of the highest view among them, and that primary's history holds no
RECONFIGURE of `e`. Then epoch `e` hadn't ended before the learner's restart: a
boundary committed earlier would be in the history of every view that `q` NORMAL
members can answer from (docs/protocol.md "Messages from before a crash"). So no
earlier run voted in an epoch after `e`, and the learner won't vote again in an
earlier one. It owes nothing any more, and later epochs can be installed from
one donor.

What it takes: members answer RECOVERY from an authenticated learner, which they
drop today because the sender isn't a member; a learner counts such answers; and
it clears `recovery_owed` in a hard state of its own. It needs no new message and
no change of a stored form. It also needs a test that the debt stays when the
history ends in a RECONFIGURE, committed or not.
