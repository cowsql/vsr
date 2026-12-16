# What the seeded scheduler found while late votes were fixed

A draft, waiting for the owner's word. Goal 434 recorded these 13 defects and fixes none
of them. It landed in main at `20fc9325`, with the records in `docs/design/open/`, each with
a replay command. Nothing here was replayed by the author of this page.

They matter to the milestone: most leave a member failed or stuck for good, and the random
tests (`random-io`, `random-io-members`) would fail on them. In 434's last campaigns, with
crashes, late votes and membership changes together, 132 of 400 seeds failed from recorded
defects. None lost a write.

## healthy-members: Fix the defects that stop a healthy member

Closes `open/commit-overtakes-start-view`, `open/waiting-route-reproposed-without-body`
and `open/catchup-abandoned-by-view-change-call`.

**Problem.** With no disk fault and no membership change, a member can end FAILED because a
COMMIT arrives before its view's START_VIEW; a primary can fail because it proposes a
request whose body it gave up; and members that lag can keep replacing each other's
catch-up by a view round.

**Change.** For each, a regression test built from its replay, then the fix its record
proposes. Start with `commit-overtakes-start-view`, which needs only reordering.

**Does not change.** Quorums and the wire format.

**Check.** One test per record, failing before its fix. The replays pass, and so do the
scheduler runs of `make check`. No campaign: at most 100 more seeds, once, at the end, with
two jobs at low priority.

## group-changes: Fix members that get stuck when the group changes

After `healthy-members`. Closes, in this order:

| Record | Effect |
| --- | --- |
| `handoff-refuses-discovery` | a member that joins the new epoch is stuck until a restart; by reading, the I/O engine triggers it |
| `epoch-transfer-needs-normal-donor` | the whole group stops, with no crash; frequent in the campaigns |
| `removed-donor-left-behind` | a learner, or a removed member, waits for ever; the most frequent |
| `check-epoch-blocks-transfer` | a transfer into the new epoch never ends |
| `discovery-passes-over-a-donor` | the one donor that could help is never asked |
| `demoted-before-installed` | a witness never installs the epoch |
| `promoted-witness-restores-older-checkpoint` | a witness made full is left with a gap in its log |
| `steady-record-races-hard-state` | the store goes back to an older state; by reading, no committed write is lost |
| `removed-member-warms-as-learner` | a removed member follows as a learner and doesn't retire |
| `discovery-sources-all-retired` | a restarted member whose seed is too old never finds its group |

**Change.** As above, one test and one fix per record. `handoff-refuses-discovery` gets one
more test over the engine. Its test over the core exists and is expected to fail
(`tests/regression/handoff_refuses_discovery`); it leaves `XFAIL_TESTS`.

**Check.** One test per record, failing before its fix. The replays pass, and so do the
scheduler runs of `make check`. At most 100 more seeds at profile 160, once, at the end,
with two jobs at low priority; a failure left gets a record.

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
