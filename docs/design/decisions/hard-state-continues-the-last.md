# Every hard state continues the last one issued

Governs: `src/protocol.c`, `src/epochs.c`, `src/transition.c`, `src/checkpoint.c`

A hard state is a whole record, and the last one stored wins. Some changes are stored
first and taken into memory only once they are safe: NORMAL at the end of a transfer,
the end of an owed recovery, the phases `INSTALLED` and `STEADY`, the role that
`STEADY` settles, and retirement. While one of them is issued and not yet taken, each
record that any module builds says what that one said.

`vsr_protocol_hard` builds every record, so the rule lives there. It starts from
memory, and the module that issued such a change adds it until memory has it, or
until something newer ends it:

- a later view, a new round or the descriptor of a later epoch that waits to be
  entered ends a NORMAL that wasn't taken;
- entering a later epoch ends a phase and the role that came with it. Within an epoch
  the stored phase never goes back. Until then the retirement of a removed donor
  stands, also in the record that fences its old epoch; no test reaches that.

`STEADY` and a checkpoint adoption both settle the role, so they exclude each other:
`STEADY` waits for a running adoption, and none starts while a `STEADY` record isn't
taken.

The last normal view needs no such care: memory takes it when the record is issued,
since a vote or an offer waits until that record is safe.

Why:

- A record built from memory alone undoes a change that it doesn't know of. The
  replica then acts on a state which its store no longer has: it sends START_VIEW
  while its record says VIEW_CHANGE, or drops an image that its record's role needs.
- What is in memory decides what the replica does, so it must not run ahead of the
  store. What is in a record decides what a restart does, so it must not fall behind
  the record before it.

Rejected:

- Issuing no other record until the change is taken. The commitment would wait for
  one more flush, and each of five places would need the same wait.
- Copying the last record issued and changing single fields. Most fields are newest in
  memory, so each builder would have to know which ones.
- Adding the role of `STEADY` to the record of an adoption that runs. The adoption
  began for the old role and ends in it, in memory too, so only one of the two can be
  right.
- Taking the change into memory as it is issued. Every reader of the phase, the role
  and the state would have to ask whether it is safe.
