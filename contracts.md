# Shapes that the changes of this goal share

The design is in the repository: `docs/protocol-restart.md` (the rules),
`docs/design/core/restart.md` (how the core does it, with the list of relaxed fences) and
the four decisions `restart-number-in-the-view`, `restart-round-holds-everyone`,
`late-member-compares-before-it-drops` and `few-records-are-flushed`. This file fixes the
names and types that more than one change uses. It never lands. No document or comment in
the repository cites it.

## 1. The number (`include/vsr.h`)

```c
#define VSR_VIEW_COUNT_BITS 40u
#define VSR_VIEW_RESTART(view) ((uint32_t)((uint64_t)(view) >> VSR_VIEW_COUNT_BITS))
#define VSR_VIEW_FIRST(restart) ((uint64_t)(restart) << VSR_VIEW_COUNT_BITS)
#define VSR_MAX_RESTART UINT32_C(0xFFFFFF)
```

`next_view` fails with `VSR_FAILURE_EXHAUSTED` where the next view would be of another
number. On epoch entry `number` is the greater of the replica's restart number and the
one in the view accompanying the epoch descriptor. The new view is `VSR_VIEW_FIRST(number)`;
the last normal view keeps its own number, with count zero. See section 5 for status.

## 2. Stored and offered state (`include/vsr.h`)

```c
enum vsr_recovery_owed {
    VSR_OWED_NONE,    /* 0 */
    VSR_OWED_RESTART, /* A restart of a replicated store that is there. */
    VSR_OWED_STORE    /* The store was missing or set aside at a start. */
};

struct vsr_hard_state {
    uint64_t view;
    uint64_t last_normal_view;
    uint64_t committed;
    uint64_t promised; /* Last restart ballot promised; 0 for none. */
    uint64_t survived; /* With origin: the report. */
    const struct vsr_epoch *epoch;
    uint32_t state;
    uint32_t role;
    uint32_t recovery_owed; /* enum vsr_recovery_owed */
    uint32_t origin;        /* A restart number, below VIEW_RESTART(last_normal_view),
                               or 0 with survived 0 before any restart. */
    uint32_t partial;       /* 0/1 */
    uint32_t reserved;
};
```

`struct vsr_log_state` gains `uint64_t survived; uint32_t origin; uint32_t partial;`, placed
before `epoch` so that the pointers stay at the end.

Rules that validation and the stores check: `promised` is 0 or at least
`VSR_VIEW_FIRST(1)`, and never goes back in a store; `survived` is at most the log's last
op; `origin` is below `VSR_VIEW_RESTART(last_normal_view)` unless all of the three are 0;
`partial` is 0 or 1. The commitment goes back only in a transaction that holds a RESTORE and
whose hard state has `VSR_VIEW_RESTART(view) > VSR_VIEW_RESTART(last_normal_view)`.

In the core `struct vsr_protocol` holds `promised`, `survived`, `origin` and `partial`,
loaded at boot and written by `vsr_protocol_hard` into every record. Offers carry the last
three.

## 3. RESTORE of a base (`include/vsr.h`, both stores)

`VSR_STORE_RESTORE_CHECKPOINT` with `count = 1` as before, or with `count = 0` and
`data = NULL` for the empty state (op 0). Let `b` be the base's op.

- The client table becomes the base's; with no checkpoint it is empty.
- If `log_begin <= b + 1`, entries through `b` go and those above stay.
- If `log_begin > b + 1`, the whole log goes. This is no corruption any more.
- The log then begins at `b + 1` and ends at the later of `b + 1` and, if it stayed, its old
  end.
- The transaction holds RESTORE and HARD_STATE only, and the hard state's commitment is at
  least `b`.

## 4. Messages (`include/vsr.h`, `src/io/codec.c`)

```c
VSR_MSG_RESTART_CALL,   /* number: 0; body: vsr_restart_call */
VSR_MSG_RESTART_ANSWER  /* number: 0; body: vsr_restart_answer */

enum vsr_restart_flags {
    VSR_RESTART_LOSSY = 1u << 0 /* An operator: go on without the lost stores. */
};

struct vsr_restart_call {
    struct vsr_nonce nonce;        /* Of this question. */
    uint64_t ballot;               /* 0: asks only, and frees who holds for the sender. */
    uint64_t leader;               /* The member that should lead; 0 names none. */
    const struct vsr_epoch *epoch; /* The sender's. */
    uint32_t gone;                 /* Bit i: member i of epoch->current, by an order. */
    uint32_t flags;                /* enum vsr_restart_flags, by an order. */
};

enum vsr_restart_answer_flags {
    VSR_RESTART_STUCK = 1u << 0, /* RECOVERING without the answers it needs. */
    VSR_RESTART_LOST = 1u << 1   /* Owes a recovery for a lost store. */
};

struct vsr_restart_answer {
    struct vsr_nonce nonce; /* The call's. */
    struct vsr_nonce hold;  /* Zero: doesn't hold for the caller. */
    uint64_t promised;
    const struct vsr_log_state *state; /* NULL: offers nothing. No entries. */
    uint32_t flags;
    uint32_t reserved;
};
```

`message.view` is the sender's view. `state` describes a retained revision of the sender's
store. For the restart round a foreign RESTORE marks the offer unfinished until the
installation record is safe, even when a gap discarded the suffix. Persist `partial` in
that RESTORE, keep it in subsequent hard states until the installation record clears it, and mark the
unfinished round offer `partial` with `log_end = committed + 1`. A view hint before
RESTORE is not a mixed history. This does not change boundary-only epoch offers. Rank
unfinished round offers by this trusted end, then lower ID. A whole offer wins an equal
end. See docs/protocol-restart.md for the unresolved longer-mix comparison.

Only whole offers in the whole winner's last normal view contribute their commitments.
That maximum alone does not certify an intervening installed number that contributed no
whole answer; see the report case in docs/protocol-restart.md, “What clients see”.
An unfinished winner carries its own prior report only if its prefix is proved identical
through the claimed `survived` across the claimed numbers, otherwise `origin = survived = 0`.
A report of zero need not mean a working commitment of zero (the checkpoint is a floor).

## 5. Events, replies, reads, status (`include/vsr.h`, `include/vsr-io.h`)

```c
VSR_EVENT_RESTART /* data: vsr_restart_order; id: 0. An operator's order. */

struct vsr_restart_order {
    uint64_t gone[VSR_MAX_MEMBERS]; /* gone_count IDs, increasing; the rest 0. */
    uint32_t gone_count;
    uint32_t flags; /* enum vsr_restart_flags */
};
```

`VSR_EINVAL` for a malformed one and for one that names the replica itself. It is accepted in
every state that takes a READ, and consumed. `vsr_io_submit` takes it like a CORE event of a
caller.

- `VSR_REPLY_RESTARTED`, the last reply status: the read's `min_op` belongs to an earlier
  restart number and may be gone.
- `struct vsr_read_barrier`: `reserved` becomes `uint32_t restart`, the number under which
  `min_op` was seen, at most `VSR_MAX_RESTART`. The size stays 24.
- `struct vsr_status`: `reserved` becomes `uint32_t restart`; `uint64_t survived` is added
  after `transition_op`. `restart` is the number of the last normal view, so it changes when
  the replica's history does. Within a live incarnation, a foreign RESTORE may stage a lower
  commitment on disk, but status must not publish that decrease under the old number (S3).
- `VSR_WAITING_OPERATOR = 1u << 4`: recovering, and only an operator's order lets the group
  go on.

## 6. Flush points (`src/protocol.c`)

Under `VSR_REPLICATED` `safe_sequence` is the stored prefix, but stays below a record of
`decisions/few-records-are-flushed` until `durable_sequence` has reached it. `sync_poll`
issues a SYNC through that record. The four kinds are recognised in one place, where a hard
state is issued (`hard_issue`), by comparison with the last one. The final old-epoch
announcement of commitment (COMMIT, or a PREPARE carrying that commitment) waits for the
full old primary's new descriptor and committed boundary to pass the existing new-epoch
flush. It must be able to donate the full history through that boundary after reboot; a
witness with a durable descriptor alone is not enough. This is not a fifth flush point.

## 7. Client library (`include/vsr-client.h`)

- `struct vsr_client_status` gains `uint32_t restart` (the latest number that a reply or an
  observation has told) and `uint32_t min_restart` (the one under which `min_op` was seen).
- `struct vsr_client_outcome`: `reserved` becomes `uint32_t restart`: the new number if this
  reply told the client of a later one than it knew, else 0.
- `uint32_t vsr_client_observe(struct vsr_client *client, uint64_t view, uint64_t applied);`
  takes a fence's view too, and returns what `outcome.restart` would say.
- A position is the pair (restart number, op), ordered by the number first. `min_op` and
  `min_restart` are the greatest pair seen. `vsr_client_read` puts both into the barrier.
- `VSR_CLIENT_STATE_VERSION` 2: the image has both numbers.

## 8. Formats

`VSR_IO_WIRE_VERSION` 3 and `VSR_IO_STORE_FORMAT` 3, each raised once, by the change "Carry
the restart number". No code reads an older one.

## 9. Who owns what

| Change | Owns |
| --- | --- |
| Carry the restart number | sections 1, 2, 4, 5 as types, validation, codec, formats and pins; the core still never leaves number 0 |
| Restore a lower base | section 3 |
| Outage during a handoff | section 6, and `docs/protocol-restart.md` "An outage in the middle of a membership change" but for the round |
| History checks per restart | the oracles |
| Run the restart round | survey, round, decision, the leader's outcome |
| Join a later restart number | screening by number, the foreign target, its fences |
| Refuse reads of lost writes | section 5's read rule |
| Tell clients of a restart | section 7 |
