# A replica that lacks its epoch's boundary refuses discoveries until it has it

Kind: bug
Affects: `src/transition.c`
Test: `tests/regression/handoff_refuses_discovery`

A replica that enters an epoch before it holds the history through the
boundary is TRANSFERRING, and can make no offer. A GET_STATE or GET_LOG that
reaches it in that epoch finds `offer_current` without an offer, because
`epoch.boundary > stable_commit`, and `receive_fetch` returns `VSR_AGAIN`.
The core reports `INPUT_BLOCKED` and leaves the message with the host.

`INPUT_BLOCKED` tells a host to service completions and deadlines and to offer
the input again. Neither lifts this refusal. Only a later message does: the
answer to the replica's own discovery. Such discoveries are common, since a
replica in a handoff asks the full members of both groups in turn, whether or
not they hold the boundary.

It shows in two ways:

- **The replica never finishes its handoff** under a host that hands over
  messages in order. The I/O engine is one: each replica has one ring of
  MESSAGEs, and a blocked head keeps the others waiting (`replica_step` in
  `src/io/loop.c`). The answer that would lift the refusal waits behind the
  refused discovery until the replica restarts. The test shows this over the
  in-memory host with messages delivered in order; no test runs it over the
  engine.
- **The host spins** if it offers the message again after each drain. With
  `work_per_step = 1` the refusal spends the whole budget, so the step also
  reports `MORE`; the drain that follows does nothing, and the next offer is
  refused again. `mem_cluster_run` does this. It tries every queued message, so
  the group converges once time moves on, but a run at one logical time never
  ends:

  ```sh
  ./tests/fuzzy/cluster 1 1 600 quiet 160
  ```

  Members 2 and 3 have installed epoch 2. Members 1 and 4 have only learned
  it. When the faults stop, discoveries of member 4 and of learner 9 wait at
  member 1, which has `work_per_step = 1` and is TRANSFERRING.
  `mem_cluster_run` spends its 100,000 actions on empty drains of member 1.

It is closed when a replica whose boundary is not committed locally consumes
such a request without an answer, as a RECOVERING replica already does with a
discovery. The asking replica's timer moves it on to the next full member. The
refusals that the replica's own completions lift (an unsafe hard state, a store
in flight, no free slot) can stay. The test then passes and leaves
`XFAIL_TESTS`.

Seed 156 at the same profile spins from the same refusal. Both fail S7.
