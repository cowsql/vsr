# A transfer that outlasts the view timeout starts a view change

Kind: question
Affects: `src/transition.c`

`begin_discovery` and `enter_view` arm the round's election timer at
`view_timeout_ns`. `vsr_transition_poll` calls `next_view` when that
timer expires while the round is a catch-up, or while a primary or backup
target is active; `view_poll` does so in a view round before it selects. A
warm-up's timer, armed by the same `begin_discovery`, is never acted on
(open/transfer-deadline-spin). Nothing renews the timer as the transfer
progresses: neither a chunk taken (`take_chunk`), nor an append, nor the
replay phase.

How it shows: a backup whose discovery, fetch and replay together take
longer than `view_timeout_ns` moves to the next view and sends
START_VIEW_CHANGE. The other members enter that view on receiving it, so
one slow catch-up of a large gap interrupts a healthy primary. The
progress is kept, since the suffix stays until proven divergent
(decisions/transfer-keeps-suffix), and the next view's transfer resumes.
`tests/regression/view_change_minimum.c` records one case where this led
to repeated elections: the catch-up could not progress at all, and each
expiry restarted the view change.

The timer is useful when the primary dies during the transfer. What is not
decided is whether a transfer that is still making progress should renew
it, for example on each chunk taken from a live source, and whether a
catch-up, which has a primary answering it, should start a view change at
all rather than rediscover.

What would close it: a decision either way, recorded in
`docs/design/decisions/`, and a test of a catch-up longer than the view
timeout that pins the chosen behaviour.
