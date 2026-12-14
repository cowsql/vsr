# Resetting a peer's send flag with sends outstanding lets a peer get two at once

Kind: question
Affects: `src/protocol.c`

`network_poll` sends one PREPARE or COMMIT to a peer at a time: it skips a
peer whose `sending` flag is set, and a SEND completion clears the flag for
the message's destination (for PREPARE_OK, the sender's own entry).
`vsr_protocol_normal` and `vsr_protocol_configuration` clear every peer's
`sending` flag. Both can run while SENDs issued before them are still with
the host.

After such a reset, the module may issue a new send to a peer while an
older one is still outstanding. The older send's completion then clears the
flag of the newer one, so a third send can follow before the second
completes. A failed old send also rewinds the peer's `sent` to `prepared`.
The number of outstanding sends stays bounded by operation slots. A backup
drops a PREPARE that starts beyond its `log_end`, and retransmission from the
acknowledged position fills the gap, so this is not known to break safety
or liveness. It does loosen the per-peer flow control: two sends issued
after the reset can be outstanding to one peer, and if the later PREPARE
arrives first the backup drops it and waits for the retransmission.

The question is whether the flag should survive a reset, or whether each
send should carry an identity, such as the view or a per-peer counter, that
its completion must match before it clears the flag.
