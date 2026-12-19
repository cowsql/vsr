# A handoff installs any donor's history, in the donor's last normal view

Governs: `src/transition.c`, `src/epochs.c`

A replica that installs an epoch from one donor takes the offer of any full member
of either group that holds the boundary as committed, whatever view change that
donor is in. It takes the donor's whole history, not only the part through the
boundary, and then stands where the donor last was NORMAL: its view becomes the
offer's last normal view, never the view the donor is changing to.

It takes that view only once it has the whole history. Until then its view in the
new epoch stays at its initial view, in memory and in the store.

Each time it asks a donor anew, it forgets what earlier donors said is committed. It
keeps the boundary and what its own log knows. If it gives a donor up and its own
committed history already passes the boundary, in the role the epoch gives it, it
asks no other: it installs what it has in the initial view, as a replica does
that learns a boundary it already holds.

A replica in quorum recovery offers no complete history. If it is INSTALLED
and its checkpoint isn't past the boundary, it can offer the boundary alone,
marked partial and placed in the epoch's initial view. Only epoch discovery
accepts this offer. Catch-up and warm-up still need a complete history in the
sender's current view; quorum recovery still needs a NORMAL primary's offer.

Why:

- The installed members can start a view change before enough others are
  installed. It needs `n - f` calls, and a member that is still TRANSFERRING makes
  none. If that member refused a donor in VIEW_CHANGE, each side would wait for the
  other for good, without any crash.
- The boundary is committed, so it is in every offer that a donor may make.
- The replica has never voted in this epoch, so it has acknowledged nothing there. A
  donor's log and last normal view are what the donor itself would vote with. A
  second replica that says the same adds no claim that a log selection doesn't
  already have to survive.
- Taking the view that the donor is changing to would be wrong: the copied log would
  outrank the one which that view selects.
- A part of a donor's log must not stand for the donor's view either. It can lack
  entries that were committed before that view, and would still outrank a log of an
  earlier view that has them. Within the same restart number, the initial
  view outranks only a shorter log of that view. So a durable restart in the
  middle of a transfer must not find the
  donor's view in its record.
- The last donor alive may know less to be committed than one that died, and while
  it changes view it learns no more. Holding it to what the dead one said would
  make the group wait for a member that isn't coming back.
- With `f = 0` a replica that lost its state uses this transfer too, and may have
  voted. It needs the donor's whole log: every commit needed that donor, so the log
  has it, perhaps past what the donor knows to be committed. That covers what was
  committed, not what the replica proposed as a primary and nobody decided
  (open/faultless-primary-reuses-op). Nor does it hold for a donor that the epoch
  removed, or after a second crash (open/lost-state-installs-partial-log).

Rejected:

- Always installing only the history through the boundary in the initial
  view. It is enough for a replica that never voted, but not for a lost-store
  member using the single-donor transfer with `f = 0`.
- Letting a TRANSFERRING member join a view change. Its vote would offer a history
  that it doesn't have.
- Keeping an installed member from changing view before the handoff is done. A dead
  primary of the initial view would then stop the group.
