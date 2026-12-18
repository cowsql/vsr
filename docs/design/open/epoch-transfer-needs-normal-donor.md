# A view change can keep a new epoch from being installed

Kind: bug
Affects: `src/transition.c`, `src/epochs.c`

Replay: `./tests/fuzzy/cluster 420 1 600 quiet 160`, which fails S6. The
schedule has no crash.
Replay: `./tests/fuzzy/cluster_late_membership 2421 1 600 quiet 160`, which
fails S6 under `VSR_REPLICATED`: the installed members stay in VIEW_CHANGE
(view 101) and the others TRANSFERRING in epoch 2.
Replay: `./tests/fuzzy/iocluster 3 1 200 quiet 36`, which fails I6: of four
members, two that installed epoch 6 stay in VIEW_CHANGE in view 1, one stays
TRANSFERRING, and the fourth, which crashed under `VSR_REPLICATED`, finds no
`n - f` NORMAL members to recover from.

How it shows: the members that installed the epoch stay in VIEW_CHANGE and
climb through views for ever, or wait in the first one they called, and the
others stay TRANSITIONING in phase TRANSFERRING.

Why it happens: the installed members start a view change before enough
members are installed. It needs `n - f` calls, so it needs a member that is
still TRANSFERRING and can't vote. That member asks the installed ones for
the history. They answer, but `receive_discovery` takes only an offer whose
`last_normal_view` is the message's view, which a donor in VIEW_CHANGE
never has. So each side waits for the other. With `f = 0` one member that is
not installed is enough.

What would close it: a TRANSFERRING member installs the history through the
boundary from any donor that installed the epoch, since the boundary is
committed whatever the donor's view. The rule for accepting the suffix past
the boundary stays.
