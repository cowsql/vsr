# A witness whose log is full waits for the checkpoints of f + 1 full members

Kind: gap
Affects: `src/checkpoint.c`

A witness has no application, so it can't take a checkpoint when its log is full.
It frees the log with a checkpoint that full members advertise, and only one that
`f + 1` of them have reached (decisions/witness-remote-anchor-publication). It
can't ask them for one either. Until then it takes no entries.

In a group with `f = 1`, two full members and a witness, the `f + 1` are all the
full members there are. While one of them is away:

- the other takes checkpoints as usual, but the witness can't use them, and its
  log only fills;
- once that is full the witness accepts no more entries, so nothing has a quorum,
  and the group answers no request;
- no answered request is lost, and nobody fails as long as the view stays. Once
  the member is back and has a checkpoint too, the witness trims, and the requests
  that waited are answered;
- each view change meanwhile stores a hard state out of the witness's reserve.
  Once that is used up its store fails. A witness moves only a tail that is
  wholly above its stored commitment (decisions/uncommitted-tail-moves), and
  these entries are committed.

The same holds if the one that is away holds back its checkpoints for another
reason, such as a disk that is full or fails. It was followed in the core's
in-memory host, with the second full member down and a steady view. That view
changes use up the reserve is read in the code.

An operator can meanwhile bring the member back, or replace it. A log of the
witness with more segments (`max_segments`) lasts longer. It should take at least
what the group writes while a member is being replaced.

To close it: let a witness use a checkpoint that fewer members hold while the
others are away, or let the group know that a witness needs one. The first
weakens what protects the state that the trimmed entries carried.
