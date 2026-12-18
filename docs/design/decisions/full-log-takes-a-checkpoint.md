# A replica whose log is full takes a checkpoint in any state

Governs: `src/checkpoint.c`, `src/transition.c`

A replica is short when the host has reported room for no more entries
(decisions/host-reports-room). A short full member that has applied something
since its last checkpoint captures one by itself, with no hint and no
`checkpoint_interval`, whatever state it is in:

- **In normal work** at once. The requests that wait go on when the host reports
  room again. If that checkpoint made no room, because entries past it hold the
  log, one more follows once everything in the log is applied, and then none
  until the host has reported room.
- **In a round that has selected nothing yet** once what it knows to be committed
  is replayed.
- **At a start** after the replay. The replica enters its recorded state only
  once the checkpoint is published.
- **At the end of a transfer, a recovery's included**, after the replay and
  before the NORMAL record.
- **Between two chunks** of a transfer that doesn't fit. A chunk is stored as
  far as there is room, and the rest is fetched again afterwards. Before the
  checkpoint the member replays what the transfer has proven: its own log through
  the lesser of the source's commitment and the last op before the fetch
  position. That position is past whatever the checkpoint covers. The application
  is fenced again once the fetch goes on. The limit of normal work doesn't hold
  here (open/transfer-checkpoints-unbounded).

It is a capture like any other, but for two things. A failed one is tried again
after `retry_ns`, and so is one put off for memory, at each poll, as long as the
replica is short. It also needs less memory than the capture baseline: the lease
and the bytes that every input leaves free (decisions/capture-deferral-under-pressure).

**A transfer that doesn't fit and has nothing to replay or capture** waits
`retry_ns` for the host and gives its selection up. What holds its log isn't
committed at the source either. The next round asks after another `retry_ns`, and
its offer tells what is committed by then. Meanwhile the member moves its
uncommitted tail to the log's end, which frees the slots behind it, so a source
that needs this very member to commit gets it in the end
(decisions/uncommitted-tail-moves). A primary elect stays until its
election timer runs out: each view it left sooner would cost every member a hard
state.

**A witness** has no application to capture. It frees its log with a remote
anchor, which a short one publishes during a round too
(decisions/witness-remote-anchor-publication), or with the checkpoint that a
transfer restores.

Why:

- Only a checkpoint lets a log free anything. What the host keeps back for one is
  spent by the records of starts, views and recoveries, so the replica must take
  it while it still fits, and not once it happens to be NORMAL: a member that
  restarts often, or whose transfer doesn't fit, may never get there.
- A start that waits costs one capture. A start that doesn't costs its records
  each time, and the log of a group that restarts with nothing to do in between
  would fill up.
- A second checkpoint for each entry that commits would cost three records to
  free one. Two in a row are what the host keeps room for.
- The requests that wait for room hold their memory until there is some. A
  capture that waited for them to let it go would wait for ever.
- A recovery has applied nothing when its fetch stops, and another transfer may
  hold entries it never heard were committed. The fetch has compared each one
  below its position with the source's, or the member holds the entry that the
  source's checkpoint closes with, so they are committed as far as the source
  says. Every stored chunk records its commitment by the same argument.
- A source may have room and never be asked for a checkpoint. A member that
  waited for one could ask for ever.

Rejected:

- Going on without a checkpoint, in the recorded state or with the transfer, and
  capturing once NORMAL. Each start would eat a part of what the host keeps back,
  and after enough of them not even the checkpoint would fit.
- Setting a full log aside and recovering from the group, as for damage. It gives
  up the member's copy of entries that may have no other, owes a quorum recovery,
  and leaves a group of one, or one whose members are all full, with nothing.
- Storing a chunk whole although it doesn't fit. The host answers a STORE past
  its log with a failure, which fences the replica.
- Taking the source's newer checkpoint when the log holds its closing entry. It
  needs a copy of the image, and the member can replay through it.
- Giving a selection up as soon as it doesn't fit. The host's next number is often
  on its way: it follows a RECLAIM that comes after the TRIM.
