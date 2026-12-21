# Keep the locally committed prefix when transferring without a rebuild

Governs: `src/transition.c`

After checkpoint adoption, a new primary, a backup taking START_VIEW, a
catch-up or a warmed learner starts its range at least one past its own
`stable_commit`. Both log begins and the published checkpoint still bound
the range. Recovery, epoch transfer and initial warm-up rebuild; they do
not use this lower bound, even when they can reuse a local image.

Why: the quorum's selected history contains every committed entry
(docs/protocol.md, “DO_VIEW_CHANGE”). START_VIEW and an established
primary's offer carry such a history. Selection rejects a log ending short
of the committed floor; the quorum argument, not the length check, proves
identity. Only local commitment proves how much the receiver already has.
It must still compare the uncommitted overlap and fetch missing entries.

A witness can represent part of that prefix by an anchor rather than an
application image. The cursor does not replace the anchor check, authorize
a LOAD below the readable log, or advance replay. Nor does it notify a
commit: a committed RECONFIGURE still reaches the epoch module through
commit notification, independently of comparison. An uncommitted boundary
above the cursor's committed lower bound is not skipped by this rule.

An intact durable restart uses the committed position of the recovered hard
state, not the pre-crash log end. A replicated restart that owes quorum
recovery cannot vote its surviving log back into service. A replica that
lost its state must rebuild, not infer a local prefix from a donor's offer.

Rejected:

- Renew the new primary's election timer. There is no primary serving the
  group meanwhile, and the work would still grow with the committed log
  (decisions/transfer-renews-election).
- Allow a longer timeout. Any fixed timeout can be exceeded by a long
  enough log, and it would also delay replacing an unavailable primary.
- Checkpoint more often in `examples/kv`. That hides the stall in the
  application that exposed it without fixing it for others.
