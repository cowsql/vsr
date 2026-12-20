# The engine caps in-flight writes at 8 per replica, assumes 4096-byte pages, and leaves authorization to the link module

Governs: `src/io/engine.c`, `src/io/engine.h`, `src/io/replica.c`, `src/io/slots.c`, `src/io/link.c`, `src/io/link.h`
Formerly: 67

- A replica may configure at most 8 `inflight_writes`: the slot table
  reserves that many per replica before any attach.
- The engine aligns its pool and ring backing memory to 4096 bytes. A kernel
  with larger pages refuses the buffer-ring registration with `-EINVAL`
  if that memory is not aligned to the kernel page size.
- The link module checks the envelope's `from` authorization against the
  link's node before it hands a body to `vsr_io_engine_deliver`, which
  verifies only that the decoded cluster is the replica's
  (decisions/message-refusals).
- Each replica carries its own ring of internal completions, so the step
  loop offers them first without a lookup; decisions/step-loop gives the
  whole order of events.
- A node's DIAL deadline handle is `limits.links + node index`, after the
  LINK handles (decisions/deadline-tie-break).
- `vsr_io_init` registers only the pool region and the buffer ring through
  the registrar; the caller sets up the shared file and buffer tables.
  Registration from the primitives
  is records the engine emits (decisions/pure-engine-primitives): an
  engine file slot given back while it may hold a file
  (`vsr_io_engine_slot_clear`: the snapshot module's dropped slots, the
  log's at detach, a failed takeover's) is emptied by a `FILES_UPDATE` of
  -1 from the engine's next prepare and returns to the free list at its
  completion, so no new file lands in it first
  (decisions/link-descriptor-takeover).

Why: Each was a gap the engine kernel's implementation had to close. The
caps turn unbounded sizing into checked arithmetic.

Rejected:

- Growing the slot table per attach: sizing would no longer be checked
  arithmetic fixed before any attach.
- A page-size probe: the fixed page size is checked where it matters, at
  the buffer-ring registration.
