# A view change can keep a new epoch from being installed

Kind: bug
Affects: `src/transition.c`, `src/epochs.c`

Replay: `./tests/fuzzy/cluster 191 1 600 quiet 160`, which fails S6. The
schedule has no crash.

How it shows: the members that installed the epoch stay in VIEW_CHANGE and
climb through views for ever, and the others stay TRANSITIONING in phase
TRANSFERRING.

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
the boundary stays. Compare open/catchup-election-timeout.
