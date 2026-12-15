# Validation latches an inconsistent completion instead of returning an error

Governs: `src/validate.c`, `src/validate.h`, `src/core.c`

The validator checks a successful completion's data twice in one walk:
its shape, against the pointer, reserved-field, domain and limit rules, and
its agreement with the operation it completes and with the storage model.
A shape error returns `VSR_EINVAL` or `VSR_ELIMIT`. A disagreement sets
`failure_code` in the validation context to `VSR_FAILURE_STORAGE`,
`VSR_FAILURE_APPLICATION` or `VSR_FAILURE_SNAPSHOT`, keeps walking the rest
of the graph, and returns `VSR_OK` unless a later shape error is found. A
LOAD RECOVERY result whose count is not one latches without walking its
items; the core issues that read with `max_count` 1, so only an empty
result gets there.
Admission in `src/core.c` then consumes the completion, charges its lease
zero bytes, and fences with the latched code before the protocol's
completion handler would run.

Why:

- The public contract gives the two cases different outcomes: a
  shape-invalid completion is an API error left unconsumed, while a
  structurally valid but inconsistent storage or application result is
  consumed and fences the instance (docs/vsr-api.md "Application
  operations and failures"; the APPLY comment in `include/vsr.h`). A single
  return code cannot say "accept and fence", so the context carries the
  failure beside it.
- Detecting the disagreement during validation, before admission, means
  the protocol never adopts an inconsistent effect. Admission can then
  charge its lease nothing, so "even an oversized invalid result cannot
  consume or overflow the retained-payload accounting" (the comment in
  `admit_event()`, `src/core.c`).
- Walking the whole graph after a mismatch keeps shape errors ahead of the
  fence: "a semantic mismatch must not skip validation of later leased
  objects" (`tests/unit/validate.c`), and the header comment of
  `vsr_validate_event` keeps returned counts and bytes above an issued
  maximum, bad domains, reserved fields and pointers as API errors. An
  adapter bug in the graph is reported to the adapter, not hidden behind a
  fence.

Rejected:

- Returning `VSR_EINVAL` for an inconsistent completion: it would leave the
  completion unconsumed, against the contract above.
- Checking agreement in the protocol's completion handlers: the lease and
  its payload charge would be taken before the effect was known to be
  invalid, which is what the zero-byte charge avoids.
