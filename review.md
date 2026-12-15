# Review of the production-readiness plan

Reviewed: `goals.md` and `production-readiness.md`, against vsr at `96b85d2`.
"Verified" means I read it in the code or document cited. "Inferred" means it
follows from that reading, and I ran nothing to show it.

## Angle 1: protocol safety

1. **BLOCKER, cold-start. The trigger does not show that ordinary recovery is
   impossible.**
   - *Sentence:* "Every member of the current group has answered a fresh
     request in this round, and more than `f` of them are RECOVERING."
   - *Why:* RECOVERING does not mean stuck. A member that already holds its `q`
     responses stays RECOVERING through the whole transfer (`recovery_poll`,
     then `target_poll`, `src/transition.c:1520`). Take three nodes: B has its
     quorum and is fetching from A when C crashes and restarts. Two members are
     RECOVERING, but B finishes, and then A and B commit and recover C. The
     answers are also taken at different times, so in a group of five "more
     than `f`" can be a count that was never true at one moment. If the round
     fires there, A and B can commit operations after they gave their offers.
     Verified in code for the states; the interleavings are inferred.
   - *Fix:* "A member counts as RECOVERING only while it has no recovery quorum.
     An answer that is counted is also a promise, made before the offer is
     read: the member stops voting, committing and completing ordinary recovery
     until the round ends or is abandoned." The design must say how an
     abandoned round releases the promise.

2. **BLOCKER, cold-start. "A higher view" can be a view already used.**
   - *Sentence:* "All members fence every older view, install the winner and go
     on in a higher view."
   - *Why:* under `VSR_REPLICATED` the hard state is not flushed, so the last
     views can be gone from every disk. The highest view known plus one can
     then be a view the group really ran. Messages, offers and
     `last_normal_view` are told apart by epoch and view alone
     (`normal_message`, `src/protocol.c:1219`; `consider_offer`,
     `src/transition.c:577`). A partitioned member that is still NORMAL in the
     old view 6 and a group restarted into a new view 6 then treat two
     different histories as one. That breaks "Ties describe the same history"
     (`docs/protocol.md`, "Preparation and view change"), and an uncached
     difference is skipped silently, since a backup ignores PREPARE entries
     below its `log_end`. Inferred from verified code.
   - *Fix:* "goes on under a restart number, stored in the hard state and
     carried by every message and offer, that orders before the view; or in a
     view proven beyond any the group can have used."

3. **BLOCKER, cold-start with restart. A member whose store was set aside makes
   an empty offer, and the group can restart from nothing.**
   - *Sentences:* "Each member offers the history it has: what its disk kept",
     and in `restart`, "A group of one with a damaged log stays up in
     RECOVERING, files kept."
   - *Why:* the two goals contradict each other. A replicated group of one has
     `f = 0`: all its members have answered and one is more than zero, so the
     round fires, the empty history wins, and the node becomes NORMAL with
     everything gone. The same happens to any replicated group whose stores are
     all damaged or missing, such as a wrong path on every node. `model.md`
     forbids it: missing or corrupt storage does not "authorize creation of a
     new cluster". With at most `f` empty members, some member still holds
     every operation that a quorum had; with more, that no longer holds.
     Under `VSR_DURABLE`, more than `f` damaged members is safe, as none of
     them votes, but the group is then stuck for good and the plan doesn't say
     so.
   - *Fix:* "A member whose store was missing or set aside answers, but offers
     no history. With more than `f` such members the round waits for the
     operator's word." Say the same of `VSR_DURABLE`, and what its operator
     does with the files that were set aside.

4. **BLOCKER, cold-start with restart. Under `VSR_REPLICATED` checkpoints are
   never flushed, so the best offer may name a checkpoint that nobody has.**
   - *Sentences:* "The group comes back by itself with what the disks kept",
     and in `restart`, "Keep the old checkpoint's file until the PUBLISH is on
     media."
   - *Why:* the core issues no SNAPSHOT_SYNC in this mode
     (`src/checkpoint.c`, the stage after CAPTURE), and that operation is the
     only thing that syncs the clients file, its directory entry and the
     application's image (`docs/design/io/snapshot.md`, "SNAPSHOT_SYNC").
     Keeping the old file does not help when the PUBLISH reached the disk and
     the new file did not: recovery then wants the new file and ends `CORRUPT`
     (`store-format.md`, Recovery step 8). `restart` then sets the whole log
     aside. A power cut soon after a checkpoint can do this on every node, and
     `cold-start` has nothing left. The application's image has the same gap,
     which the library can't see. A witness can also win with a log trimmed
     past a checkpoint whose full members lost it. Until now this was harmless,
     because a restarted replica always rebuilt from a peer. Verified, except
     the group-wide case, which is inferred.
   - *Fix, in `restart`:* "Under `VSR_REPLICATED` too, a checkpoint's file, its
     directory entry and the application's image are on media before its
     PUBLISH is written, and no log is trimmed before that; commits don't
     wait." Add to `cold-start`: "An offer counts only if its checkpoint can
     still be installed from some member."

5. **BLOCKER, cold-start. A member that comes back late can't rejoin through
   ordinary recovery.**
   - *Sentence:* "If it does return, it rejoins through ordinary recovery."
   - *Why:* a member's recorded commitment is a floor it never goes below. Boot
     sets `stable_commit` from the disk (`src/protocol.c:1390`), `reset_round`
     raises `committed_floor` to it, and `select_best` fails the replica with
     `VSR_FAILURE_INVARIANT` when the selected log ends at or below the floor
     (`src/transition.c:608`). A differing entry at or below `stable_commit`
     fails it too (`compare_chunk`, `append_chunk`). So a member that returns
     with more history than the group kept is FAILED at every start, against
     owner decision 1. A member that was only partitioned never enters recovery
     at all: it is NORMAL or in VIEW_CHANGE, catches up, and meets the same
     fence. A learner that was ahead drops every discovery reply, whose
     commitment is below its floor (`receive_discovery`), and never follows
     again. Verified.
   - *Fix:* "A replica that learns of the restart, whether it restarted or was
     only cut off, and learners too, drops its own log, commitment and
     application state and rebuilds from the group. This is the one case where
     a commitment goes back." The design must list every fence this relaxes.

6. **MAJOR, cold-start. With a member gone for good, one restart is enough to
   stop the group, and the round never starts.**
   - *Sentence:* "With `f` or fewer, the ordinary protocol still works and must
     be left to do so."
   - *Why:* this holds only if every other member is up. Take three nodes: C is
     gone for good, B is running, A restarts. A needs two NORMAL peers and has
     one; B alone has no quorum. One member is RECOVERING, which is not more
     than `f`, so the operator's call changes nothing. This is owner decision
     3's "with an operator's word if a node never returns". Verified against
     `recovery_poll`.
   - *Fix:* "Members the operator named count together with the RECOVERING ones:
     the round runs when the two exceed `f`."

7. **MAJOR, cold-start. A member that crashed during a recovery offers a log
   that its `last_normal_view` doesn't describe.**
   - *Sentence:* "The best offer wins, by `(epoch, last_normal_view, log_end)`,
     as in a view change."
   - *Why:* during a recovery, `append_chunk` and the RESTORE store the new
     history and a raised commitment while the record keeps the old
     `last_normal_view`, which moves only at the end
     (`src/transition.c:1321`). Such a member ranks below one with a higher
     `last_normal_view` and a shorter log. Its commitment still raises the
     floor in `consider_offer`, so selection fails with
     `VSR_FAILURE_INVARIANT`. In a view change this can't arise, because a
     RECOVERING member makes no offer. Verified; the crash sequence is inferred.
   - *Fix:* "A history whose installation was not finished is marked as such
     and is offered only under a rule the design proves. The commitments of
     losing offers don't bound the winner."

8. **MAJOR, cold-start. The check on the new history is false for correct
   runs.**
   - *Sentence:* "all members agree on one history, which is a prefix of, or
     equal to, what they had."
   - *Why:* a correct winner can hold entries that were never committed, and
     differ from what others had. Take B, the old primary of view 5, cut off
     with uncommitted entries 151 to 200, while A and C commit other entries
     from 151 in view 6. A power cut removes view 6 from the disks of A and C.
     B's log wins, and it is neither a prefix nor an extension of the committed
     history. A test written to this sentence fails a correct build, or leads
     the builder to truncate good data. Inferred from the ranking rule.
   - *Fix:* "The new history equals one member's surviving history up to its
     end. It contains every operation committed in a view at or below that
     member's last normal view that its disk kept. If any member never went
     down and all members answered, no committed operation is lost."

9. **MAJOR, storage-trouble. A member that can't store still moves to higher
   views in memory, and disrupts the group when its disk heals.**
   - *Sentences:* "A member that can't store doesn't try to become primary.
     When no member can store, the group waits without changing views over and
     over."
   - *Why:* a vote needs a stored hard state (`view_poll` returns unless
     `hard_safe`), so this is safe. But `vsr_transition_poll` calls `next_view`
     for a catch-up or an expired election without asking for a safe hard state
     (`src/transition.c:1731`). A stuck backup also gets there by itself: with
     its cache full of unstored entries, a PREPARE is refused with `VSR_AGAIN`
     before the election timer is renewed (`normal_message`,
     `src/protocol.c:1265`). Its first act after healing is then a
     START_VIEW_CHANGE that removes a healthy primary. The second sentence also
     misses the common case where one of three can store: that member moves to a
     new view at every timeout and writes a hard state each time. Verified.
     For the rest, a view change completes when a quorum can store and can't
     otherwise, which is right.
   - *Fix:* "A member that can't store neither starts a view change nor raises
     its view by a timeout. While fewer than a quorum can store, no member
     changes views over and over."

10. **MAJOR, busy-loops. The catch-up change doesn't close the record it
    claims, and the core can't see progress in the longest step.**
    - *Sentence:* "a catch-up that keeps making progress renews its election
      timer", under "Closes ... `open/catchup-election-timeout`".
    - *Why:* the record and the code also cover a view change's own transfers
      (`TARGET_PRIMARY`, `TARGET_BACKUP`, `src/transition.c:1731`). A backup that
      needs a long transfer after START_VIEW interrupts a healthy primary in
      the same way, yet "Does not change: When any other timer fires" forbids
      fixing it. And a checkpoint is one FETCH operation, so the core sees
      nothing between its issue and its completion. With a large image the
      timer still expires. Verified.
    - *Fix:* "a catch-up, or a backup's transfer after START_VIEW, that keeps
      making progress renews its timer. Progress is a chunk taken, an entry
      applied, or a FETCH or INSTALL still outstanding; a FETCH whose source
      died must end by itself." Application FETCH is the caller's, so
      `vsr-api.md` must ask for that.

11. **MAJOR, busy-loops. Followed as written, the change leaves one spin and
    slows one retry.**
    - *Sentence:* "the round's `retry_at` only with its hard state stored and no
      active target, `election_at` only for the rounds and targets that use it."
    - *Why:* a view round uses `election_at`, but `view_poll` looks at it only
      once the hard state is safe. With a STORE held longer than
      `view_timeout_ns`, which is the hung disk of `storage-trouble`, the past
      election time is still reported and the host spins. The other way round,
      a replica with no store and a later seed runs its discovery without a
      stored hard state (`uninitialized_hint`, `discovery_poll`). Its retry
      would no longer be reported, which contradicts "Does not change". The
      fetch server has a third case: after a RETRY, `server_poll` waits for
      payload budget with its `retry_at` already past. Verified in code.
    - *Fix:* "Report a timer exactly when the poll would act on it at that time:
      the view round's `election_at` too needs a stored hard state, a hinted
      discovery needs none, and a server slot that waits for memory reports
      none." The test must hold the STORE past `view_timeout_ns`.

12. **MAJOR, backup-down. A plain COMMIT can't be issued to a member whose last
    SEND hasn't completed.**
    - *Sentence:* "One way is to issue a plain COMMIT to a lagging member
      instead of waiting for its PREPAREs to catch up."
    - *Why:* `network_poll` skips a peer while `sending` is set
      (`src/protocol.c:1088`). A dead member that refuses connections answers
      RETRY, but one behind a network that drops packets keeps its SEND on the
      wire until TCP gives up, and an established link has no timeout of its
      own (`docs/design/io/link.md`, "Carrier election and idle links"). The
      boundary then waits as long, and `dead_backup_apply` doesn't show it,
      since it completes SENDs RETRY. Limiting the wait is safe otherwise:
      notification gates only the membership change, and a member that misses
      the last COMMIT is sent NEW_EPOCH. Verified for the core; the length of
      the wait is inferred.
    - *Fix:* "The wait ends for a member whose SEND is still outstanding after
      `retry_ns`; it learns the epoch from NEW_EPOCH." Add a case where the dead
      member's SENDs never complete.

Checked and fine: treating a damaged `VSR_DURABLE` store as lost is as safe as
the missing store the protocol already handles, witnesses included, with at
most `f` members lost, because the recovering member votes for nothing until
`q` others answer. A primary that can't store may stop at any moment, since
silence is always safe. Nothing else relies on the `commit_sent` wait. Old
messages from before a restart can't be counted as fresh answers, as nonces
carry the incarnation.
