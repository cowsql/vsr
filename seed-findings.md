# What the seeded scheduler found while late votes were fixed

A draft, waiting for the owner's word. Goal 434 recorded these defects and fixes none of
them. The records are in `docs/design/open/` on its branch, each with a replay command,
so this work starts once 434 has landed. Read from `dd76632a` and `42fdc310`; nothing here was replayed
by the author of this page.

They matter to the milestone: each leaves a member failed or stuck for good, and the
random tests (`random-io`, `random-io-members`) would fail on them.

## healthy-members: Fix the defects that stop a healthy member

Closes `open/commit-overtakes-start-view`, `open/waiting-route-reproposed-without-body`,
`open/steady-record-races-hard-state` and `open/catchup-abandoned-by-view-change-call`.

**Problem.** Without any disk fault, a member can end FAILED because a COMMIT arrives
before its view's START_VIEW; a primary can fail because it proposes a request whose
body it gave up; a hard-state record can put an older state back on disk; and members
that lag can keep replacing each other's catch-up by a view round.

**Change.** For each, a regression test built from its replay, then the fix its record
proposes. Start with `steady-record-races-hard-state`: it is the only one that may lose a
committed write, under `VSR_DURABLE`. Task 534 adds that judgement to the record.

**Does not change.** Quorums and the wire format.

**Check.** One test per record, failing before its fix. The replays pass, and so do seeds
1 to 1000 at 600 steps at profiles 0, 12, 93, 128 and 221.

## group-changes: Fix members that get stuck when the group changes

After `healthy-members`. Closes `open/epoch-transfer-needs-normal-donor`,
`open/check-epoch-blocks-transfer`, `open/handoff-refuses-discovery`,
`open/demoted-before-installed`, `open/removed-donor-left-behind`,
`open/removed-member-warms-as-learner` and `open/discovery-sources-all-retired`.

**Problem.** Around a RECONFIGURE a member can wait for ever. The worst case stops the
whole group with no crash: a view change starts before enough members have installed the
new epoch, and each side waits for the other. The one most likely to be met is
`handoff-refuses-discovery`: a member that joins the new epoch refuses other members'
questions, and by reading the I/O engine then never hands it the answer it waits for, so
it stays stuck until a restart.

**Change.** As above, one test and one fix per record. `handoff-refuses-discovery` comes
first, with one more test over the engine. Its test over the core exists and is expected
to fail (`tests/regression/handoff_refuses_discovery`); it leaves `XFAIL_TESTS`.

**Check.** One test per record, failing before its fix. The replays pass, and so do seeds
1 to 300 of 600 steps at profile 160 and 1 to 100 at 255. Any failure left has a record.

It lands before `random-io-members`, whose last check can't pass without it.

## Open questions

1. **Do both goals go ahead?** *Recommendation:* yes, as two goals.
2. **How old may the seed of a restarted node be?** A node that lost its disk asks only the
   members its configured seed names. If they have all left the group, it never finds it.
   *Recommendation:* the contract says that the host gives a seed with at least one
   current member. The host must know the current members' addresses anyway, and asking
   retired members to go on redirecting fails once their machines are gone.
3. **A removed member that missed its removal.** It becomes a learner instead of retiring.
   *Recommendation:* it retires, as any other removed member does. The builders' to settle
   unless it turns out to change the contract.
