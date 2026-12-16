# A donor whose request can't be sent at once is passed over

Kind: bug
Affects: `src/transition.c`

Replay: `./tests/fuzzy/cluster 54 1 600 quiet 255`, which fails S6.

How it shows: a member stays TRANSITIONING in phase TRANSFERRING although a
NORMAL member of the epoch could give it the history. Each retry sends its
GET_STATE to the same other member, which can't answer.

Why it happens: `discovery_poll` picks the next donor (`epoch_peer`,
`warm_peer`) and then tries to send. When no operation is free the send is
refused, and the next poll picks again, so the donor it picked is never
asked. Who is asked depends on how many polls pass until an operation is
free. In seed 54 the replica has two operations, and at the timer both are
taken. The two full members take turns, and every retry needs an even number
of tries, so it always ends on the second.

That one is RECOVERING. Its recovery needs an answer from each of the three
other members, and the member that can't install the epoch is one of them, so
neither ends. No more than `f` members have lost their state.

What would close it: move on to the next donor once a request was sent, not
when it was refused.
