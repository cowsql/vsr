# The restart number is the high part of the view

Governs: `include/vsr.h`, `src/epochs.c`, `src/transition.c`, `src/protocol.c`, `src/reads.c`, `src/client/client.c`

A group that restarts from what its disks kept (docs/protocol-restart.md) goes on under a
number of its own. The number is the high 24 bits of the view. On entering an epoch, a
replica starts at count zero in the greater of its current number and the one in the
view accompanying the descriptor. This keeps it from going back to an earlier number.
The last normal view keeps its own number at count zero: it names the local history.
Nothing else stores the number: whoever needs it takes it from a view with
`VSR_VIEW_RESTART`. Only what can't hold a view names it apart: the status, a read
barrier and the client's bookkeeping.

Why:

- The last views of the old number may be gone from every disk, so the view after the
  last one known may have been used. Only something that orders before the view is safe.
- Every message, hard state, entry, checkpoint, offer, fence and reply already has a view,
  and every comparison of views then orders the restart first. No selection rule, screen
  or fence needs a second comparison that could be forgotten.
- An entry is named by epoch, view and op. With the number in the view, an entry proposed
  after a restart never has the name of a lost one, so the checks that compare names, such
  as the one for a checkpoint's closing entry, stay right.

2^40 views last for 34 years at a thousand view changes a second, and 2^24 is 16 million
restarts of one group.

Rejected:

- **The next epoch, with the same members.** An epoch begins at a logged boundary that the
  old group commits, which is what an outage makes impossible. The next epoch may also have
  been used and lost, like the next view.
- **A field of its own beside the view.** Six messages and records are built in as many
  places, and entries and checkpoints would need it as well. Every place that compares
  views would have to compare it first.
- **A random number.** It is unique without a promise, but it doesn't order, and a late
  member must know which of two histories is the later one.
