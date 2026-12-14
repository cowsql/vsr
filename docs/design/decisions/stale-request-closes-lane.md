# STALE_REQUEST leaves the outcome unknown and closes the lane to new requests

Governs: `src/client/client.c`, `include/vsr-client.h`, `tests/unit/client.c`
Formerly: io-design 64

A `FAILED` reply with `STALE_REQUEST` means the command's outcome is unknown:
it may have executed, so the caller must not resubmit it as a new request.
The lane then refuses `vsr_client_begin` with EINVAL until it is closed and
a fresh incarnation is opened. The mark is in memory only and is not part of
the export image, so a caller closes such a lane before exporting.

Why: a caller trusting "never executed" would run a command twice, and a lane
whose counter is behind the cluster's cannot safely continue.

Rejected: leaving the lane IDLE and usable. Its next request would carry a
number the cluster already judges stale.
