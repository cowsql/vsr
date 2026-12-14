# A range fetch is sized from the payload budget free when it is sent

Governs: `src/transition.c`

`fetch_budget` sizes each range GET_LOG or GET_STATE a transfer sends:

- the budget is the payload budget free now, less the standing input
  progress reserve (`progress_bytes`);
- it is never below `command_bytes + manifest_bytes`, the one entry every
  fetch may reserve, and never above `message_bytes`;
- the entry limit is as many commands as fit in that budget beside
  `manifest_bytes`, capped at `batch_entries`;
- the byte limit is `manifest_bytes` plus that many `command_bytes`.

A chunk that no longer fits when it arrives is not admitted (the core
reports input blocked, or refuses one that could never fit beside the
reserve). The retry timer fetches it again, sized to the budget free then,
and the old chunk no longer matches the outstanding fetch.

Why: a chunk is an input this replica must admit with its progress reserve
intact. Asking for more than it can hold would make every large chunk
refused, and the transfer would never advance. Asking for as many entries
as fit moves a batch per round trip instead of one entry (the comment on
`fetch_budget`; docs/vsr-api.md "Log and checkpoint transfer"; the test
`batched_log_transfer` in `tests/integration/transitions.c`).

Rejected: a fixed one-entry fetch, which is always admissible but costs a
round trip per entry; and a fixed `message_bytes` fetch, which a replica
under payload pressure cannot admit.
