# A capture deferred for capacity stops checkpoint advertisements

Kind: bug
Affects: `src/checkpoint.c`

On an idle full replica, `vsr_checkpoint_poll` runs the capture trigger
before `advertisement_poll`. When a hint or `checkpoint_interval` is due
and the capture baseline is unavailable, the trigger returns the result of
`maintenance_evict`. When nothing can be evicted, that result is false,
and the poll ends without reaching the advertisement step. A hint stays
set and an interval trigger stays due until a capture succeeds, so while
capacity stays short the replica sends no `VSR_MSG_CHECKPOINT`, not even
its scheduled heartbeat round.

Witness coverage is reset at each new epoch and starts empty after a
witness restarts. A witness that needs fresh promises from this member
does not get them, so it can neither trim its log nor publish a remote
anchor until capture capacity returns. Nothing ties advertising to that
capacity: an advertisement sends the published descriptor the module
already retains and reserves no completion bytes.

No test reproduces it. A test would hold a full replica below the capture
baseline with a capture due, as `capacity_deferral` in
`tests/integration/capture.c` does, and check that a witness still
receives its advertisements. Falling through to `advertisement_poll` when
the eviction does nothing would close it.
