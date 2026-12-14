# A non-OK REPLY ends admission, a stale RELEASE is ignored, and a malformed op completes FAILED

Governs: `src/io/loop.c`, `src/io/engine.c`, `src/io/engine.h`, `src/io/store.c`
Formerly: io-design 131

- A REPLY whose status is not OK ends the client's admission
  (`vsr_io_store_replied`, decisions/admission-in-flight-flag) whatever
  that status, BUSY included.
- A RELEASE of an engine lease frees it only while it is LEASED. A
  RELEASE of a QUEUED, FREE or older-generation id is ignored and counted
  in `releases_rejected`.
- A LOAD, STORE, SYNC, RECLAIM or snapshot op the module refuses as
  malformed completes FAILED.
- A second RECOVERY LOAD, the store being open already, completes FAILED.

These FAILED completions are decided at once and fed `retry_ns` later
(decisions/step-loop).

Why: The core owns the reply; the engine only needs to know the request
is no longer in flight. A stale RELEASE is a caller or core bug that must
not free a lease someone else now holds. FAILED is the core's fence for an
op the engine cannot carry out, which is what a malformed op is.

Rejected:

- Asserting on stale releases: a caller bug would abort the process.
- Ignoring malformed ops: the core would wait for ever.
