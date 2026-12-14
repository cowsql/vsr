# Two texts say a witness RESTORE counts retention promises

Kind: doc
Affects: `docs/vsr-api.md`, `src/transition.c`

The checkpoint module stores a witness's RESTORE without counting any
retention promises (decisions/witness-restore-without-promises). Only TRIM
and the publication of an advertised remote anchor count coverage. Two
texts say otherwise:

- docs/vsr-api.md "Log and checkpoint transfer": "Coverage by `f + 1` full
  members is required only for retained entries a RESTORE or TRIM
  discards". A RESTORE can discard retained entries, those that do not end
  in the anchor's own boundary entry, with no coverage at all.
- The comment above the `VSR_MSG_CHECKPOINT` case in `src/transition.c`
  says a member "still needs the promises that RESTORE and TRIM count".

Removing RESTORE from both sentences, and naming remote-anchor publication
beside TRIM, would close it.
