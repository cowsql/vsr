# A witness keeps a remote anchor its own anchor has passed

Kind: bug
Affects: `src/checkpoint.c`

A witness retains one advertised checkpoint as its remote anchor
(decisions/witness-remote-anchor-publication). `vsr_checkpoint_event`
replaces a held anchor only with one whose op is smaller, and the idle
poll publishes it only while its op is beyond `checkpoint_op`. Nothing
else releases it within an epoch: only publication, a change of
`current.epoch` (`reset_coverage`) and `vsr_checkpoint_stop` call
`release_remote`.

A witness adoption moves `checkpoint_op` without touching the held
anchor. A witness that retained anchor X and then restores a donor's
checkpoint at or above X through `vsr_checkpoint_adopt` (a transfer while
publication waited for `vsr_transition_busy`, for example) is left holding
X with `X <= checkpoint_op`. X can never be published, and every later
advertisement is beyond X, so none replaces it. Until the epoch changes,
the witness publishes no newer anchor, its TRIM stops at the restored
checkpoint, its retained log grows, and the stale anchor's lease stays
retained.

No test reproduces it. A test would let a witness retain an advertised
anchor, hold its publication with a running transfer that restores that
same checkpoint, then advertise a newer one and check that the witness
publishes it and trims. Releasing the remote anchor when its op is at or
below `checkpoint_op`, in the poll or when publication moves
`checkpoint_op`, would close it.
