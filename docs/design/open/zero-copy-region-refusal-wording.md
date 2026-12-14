# Two records say a zero-copy send outside its region completes once

Kind: doc
Affects: `docs/design/decisions/zero-copy-completion-count.md`, `docs/design/decisions/executor-contract-conformance.md`

Both records say that translation refuses a `FIXED_BUFFER` address outside
the registered region, and that such a refusal completes once with `MORE`
clear:

- decisions/zero-copy-completion-count lists "a `FIXED_BUFFER` address
  outside the region" among what translation rejects;
- decisions/executor-contract-conformance says "one outside it is refused
  at translation".

This holds for every record except a zero-copy send. For a zero-copy send,
`src/io/uring.c` leaves the range check to the kernel, whose `-EFAULT`
comes with `MORE` and is followed by a `NOTIF`. The simulation fails the
send at start (`check_memory` in `src/sim/net.c`) and posts both
completions too. `scenario_send_zero_copy` in
`tests/integration/executor_conformance.c` checks both executors for this:
"-EFAULT outside the region (still with a NOTIF)".

To close it, both records should exclude the zero-copy send from the
translation refusal, and say that it completes `-EFAULT` with its `NOTIF`.
