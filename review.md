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
     then `target_poll`, `src/transition.c:1526`). Take three nodes: B has its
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
     (`normal_message`, `src/protocol.c:1230`; `consider_offer`,
     `src/transition.c:580`). A partitioned member that is still NORMAL in the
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
     past a checkpoint whose full members lost it. Today the same gap stops one
     node at its start; with `cold-start` the group depends on these files.
     Verified, except the group-wide case, which is inferred.
   - *Fix, in `restart`:* "Under `VSR_REPLICATED` too, a checkpoint's file, its
     directory entry and the application's image are on media before its
     PUBLISH is written, and no log is trimmed before that; commits don't
     wait." Add to `cold-start`: "An offer counts only if its checkpoint can
     still be installed from some member."

5. **BLOCKER, cold-start. A member that comes back late can't rejoin through
   ordinary recovery.**
   - *Sentence:* "If it does return, it rejoins through ordinary recovery."
   - *Why:* a member's recorded commitment is a floor it never goes below. Boot
     sets `stable_commit` from the disk (`src/protocol.c:1392`), `reset_round`
     raises `committed_floor` to it, and `select_best` fails the replica with
     `VSR_FAILURE_INVARIANT` when the selected log ends at or below the floor
     (`src/transition.c:612`). A differing entry at or below `stable_commit`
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
     `src/protocol.c:1277`). Its first act after healing is then a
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
      (`src/protocol.c:1087`). A dead member that refuses connections answers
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

## Angle 2: the I/O layer and the disk

1. **BLOCKER, receive-stall. The bug is already fixed on main, by the very
   rule the goal says is not built.**
   - *Sentences:* "Goal 3 of `docs/design/draft/fixed-shapes-counted-units.md`,
     one slab per possible lease, is not built", "The pool's minimum size"
     (does not change), and "A regression test over `tests/lib/io_world` stalls
     before the change".
   - *Why:* commit `5b84627` (PR #152) landed it on 2026-12-15 as
     `decisions/lease-slabs`: each attach needs a slab for every lease region,
     and provision keeps that share out of the ring (`src/io/pool.c:86`,
     `include/vsr-io.h:405`). The draft was deleted in `96b85d2`. The same
     decision rejects this goal's own idea: "Asking the core to release cached
     entries when the pool runs dry". I ran the goal's 40 KB configuration (64
     KiB slabs, `log_cache_entries` 32) in a scratch build of main: with the
     pool the rule asks for it commits 100 requests on three seeds, and with
     the old minimum `vsr_io_attach` returns `VSR_ELIMIT`. So the test can't
     fail first, and the builder finds nothing to fix. This also contradicts
     owner decision 4, which only the owner can resolve.
   - *If the rule is taken out again*, evicting stored entries is not enough.
     With a stuck disk nothing more becomes stored, so the cache pins slabs
     until the disk heals, and a second, healthy replica on the same engine
     goes deaf with it, against owner decision 2. Hot LOADs also count on the
     leases' share for their slab (`decisions/hot-load-copies`). Inferred.
   - *Fix:* drop the goal and keep `decisions/lease-slabs`. Or write: "Remove
     the leases' share that `decisions/lease-slabs` added, replace that
     decision, and give hot LOADs and unstored entries slabs of their own."

2. **BLOCKER, restart. A changed option would make a node throw its healthy
   log aside.**
   - *Sentence:* "a store that can't be read back is treated like a lost disk:
     set the damaged files aside".
   - *Why:* recovery returns the same `CORRUPT` for damage and for a superblock
     whose `block_bytes`, `segment_bytes` or `header_blocks` differ from the
     options (`recovery_superblocks`, `src/io/store.c:3452`). `header_blocks`
     follows from the core's limits. An operator who changes one of them and
     restarts a `VSR_DURABLE` group sets aside every intact log, and the group
     has lost its data. "Does not change" excepts only the cluster, the replica
     and the durability mode. A log with more slots than `max_segments`, or
     with more entries or clients than the options allow, is the same case
     under `FAILED`. Verified.
   - *Fix:* "A log whose valid superblock names another geometry, or that
     exceeds the configured limits, refuses to start with its own error and is
     never set aside. Only a failed checksum, a missing part or contradictory
     contents count as damage."

3. **BLOCKER, storage-trouble. A STORE that waits for a full log, or for a full
   operation index, can wait for ever.**
   - *Sentence:* "The same for the store's own limits: log slots, the operation
     index and the client table. The STORE waits".
   - *Why:* STOREs apply in sequence order, and a held one holds every later one
     (`docs/design/io/store.md`, invariant 2). What frees slots and index
     entries is a checkpoint's PUBLISH and TRIM, which are later STOREs. The
     held APPEND blocks them, so nothing ever frees. My scratch run hit this
     state: with no checkpoint, 40 KB commands filled the 8 slots at request 68
     and the primary ended FAILED; under the goal it would hang instead. Waiting
     is right only for what ends by itself: a capture, a queued load, a flush
     or a RECLAIM. A full client table never frees, as nothing retires a client.
     Verified in code; the deadlock is inferred.
   - *Fix:* "The core stops taking new entries while the log and the index
     still hold room for one checkpoint's own transactions, and starts that
     checkpoint itself. A STORE waits only for something that frees without a
     later STORE."

4. **BLOCKER, storage-trouble. After a failed flush the data is no longer all in
   memory.**
   - *Sentence:* "After a failed write or flush, the data is written again from
     memory before the next flush".
   - *Why:* the ring protects only unwritten bytes: the written floor is the
     oldest incomplete write (`docs/design/io/store.md`, "Packing" 3). In
     FDATASYNC mode bytes written but not yet flushed can be overwritten at
     once, so a failed flush can leave nothing to write again. Keeping them
     changes the ring rule, whose promise is that writes alone end every hold,
     and makes a STORE wait for flushes. Writing again also goes against
     `decisions/blocks-never-rewritten`, and `no-split-writes` rejects two
     writes over one range; the goal names only the latter. A clients file's
     data is not in memory either. Verified.
   - *Fix:* "In FDATASYNC mode the ring keeps bytes until a flush covers them,
     and asks for a flush before it fills. The same bytes go to the same blocks
     again, never while the first write is out. A clients file whose sync
     failed is captured again. Amend `tail-ring`, `blocks-never-rewritten`,
     `no-split-writes`, `store-completes-before-write` and `freeing-floor`."

5. **MAJOR, storage-trouble. Four disk failures outside STORE and SYNC still
   fail the replica.**
   - *Sentence:* "A failed or impossible write never fails the replica. The
     STORE or SYNC is held".
   - *Why:* any SNAPSHOT_SYNC that isn't `OK` latches a failure
     (`docs/vsr-api.md`, the table of non-success handling), so a full disk
     during a durable checkpoint fails the replica. So do a cold read that ends
     `-EIO` (LOAD `FAILED`), a clients file that can't be opened or read for a
     held RESTORE, and the application's own half of a SNAPSHOT_SYNC. The check
     "for each of ENOSPC, EIO and a hang" meets them as soon as a checkpoint
     falls inside the fault. Verified.
   - *Fix:* add: "A SNAPSHOT_SYNC, cold read or base load that fails for a
     passing reason is retried too; the core gives the checkpoint up rather
     than failing. `vsr-api.md` says how the application reports such a
     failure."

6. **MAJOR, storage-trouble. Removing CONTINUE takes away an ability that the
   rule asks for.**
   - *Sentence:* "`on_write_error` goes away: there is one behaviour."
   - *Why:* under CONTINUE a `VSR_REPLICATED` member with a dead disk serves
     from memory with no limit in time. Under the goal its STOREs are held once
     `write_behind_bytes` are unwritten, and it stops voting. A replicated group
     whose disks are all full then answers nothing, where today it can go on,
     and owner decision 2 says it "does what it can". Verified for the code; the
     choice is open.
   - *Fix:* the owner should decide. Either "Under `VSR_REPLICATED` a member
     whose disk fails goes on from memory within the log's limits, and writes a
     fresh log once the disk works", or say that answering stops, and why.

7. **MAJOR, storage-trouble. A hung disk stops more than writes, and the node
   can't then be shut down.**
   - *Sentences:* "answers what it can from memory", and "retried with a delay
     until it succeeds".
   - *Why:* a hung write never completes, so there is nothing to retry. Once a
     STORE is held, commitment stands still, as it is itself a STORE, and
     nothing new is applied. One hung cold read blocks every later LOAD, as a
     replica has a single read in flight and the queue is in order.
     `vsr_io_store_close` is `EBUSY` while any record is in flight
     (`src/io/store.c:4607`), so detach and `vsr_io_close` never finish, for
     every replica on that engine. Verified.
   - *Fix:* "With a hung disk the replica still answers retries of completed
     requests that are in memory and causal reads, and nothing else. Hot loads
     pass a hung cold read. `vsr_io_detach` stays `EBUSY`, the status says why,
     and the host may end the process."

8. **MAJOR, restart. Setting files aside needs room and names that the goal
   doesn't provide.**
   - *Sentence:* "The files are kept, never deleted".
   - *Why:* the log is preallocated, so the old one keeps its full size while
     the new one allocates as much again. On a disk sized for one log, creation
     ends `ENOSPC`, which fails the replica today and would wait for ever after
     `storage-trouble`. `RENAMEAT` has no "don't replace" flag
     (`include/vsr-io.h:101`), so a fixed name overwrites the first set-aside
     log at the second damage. There is no directory listing to find a free
     name, or to find the clients files of an unreadable log. The creation's
     temporary file is also left behind by a crash, and `O_EXCL` then fails.
     Verified.
   - *Fix:* "Set-aside files get a random suffix from the engine's generator.
     Without room for a new log the replica waits, and its status names the
     files to move away. Clients files that a lost log named stay under their
     own names. A leftover temporary log is replaced."

9. **MAJOR, restart. The application's image is also on the disk, and can stop
   every start.**
   - *Sentences:* "whatever the crash left on its disk", and "Keep the old
     checkpoint's file until the PUBLISH is on media ... the snapshot module is
     the likely place."
   - *Why:* a full replica installs the recovered checkpoint at every start, in
     both modes (`vsr_checkpoint_recover`, called before the mode is looked at
     in `vsr_transition_boot_loaded`). An INSTALL that fails latches
     `VSR_FAILURE_APPLICATION` (`src/core.c:642`). A damaged or lost image thus
     stops every start, which no words of the goal cover. And the snapshot
     module forwards a DROP to the application before it unlinks its own file,
     so delaying only its unlink keeps the clients file and loses the image.
     Verified.
   - *Fix:* "An INSTALL of the recovered checkpoint that fails with `CORRUPT` or
     `NOT_FOUND` counts as a damaged store. The whole DROP, the application's
     half included, waits until the PUBLISH is on media."

10. **MAJOR, restart. "A passing reason" isn't defined, and opening the log has
    no owner.**
    - *Sentence:* "A read that fails for a passing reason is retried. It is not
      damage."
    - *Why:* `-EIO` from a bad sector never passes. Retried for ever, the node
      never starts, against owner decision 1; taken as damage at once, one
      transient error sets a good log aside. The first OPENAT fails the store on
      any errno but `ENOENT` (`file_done`, `src/io/store.c:2515`), so `EMFILE`,
      `ENFILE` or `ENOMEM` at a start ends FAILED. Neither this goal,
      `storage-trouble` (writes) nor `engine-shortage` (slots) names that.
      Verified.
    - *Fix:* "`EIO` on the same range is damage after a stated number of tries
      over a stated time; `ENOMEM`, `EAGAIN`, `EMFILE` and `ENFILE` never are.
      Opening and creating the log retry them too."

11. **MAJOR, engine-shortage. Two lists don't hold every errno, and a listener's
    setup is not "before anything runs".**
    - *Sentences:* "Sort every errno the engine can get into two lists, shortage
      or programming error", and "A shortage at start-up, before anything runs,
      is still returned to the caller."
    - *Why:* `EADDRINUSE`, `EADDRNOTAVAIL` and `ENETDOWN` are neither, and they
      are common when a node restarts. The goal's rule would force them to stop
      the engine or be retried in silence. Listeners are set up by the first
      prepared batch, not by `vsr_io_init`, and a failure there is fatal through
      `vsr_io_stats.failure` by `decisions/executor-contract-conformance`, which
      the goal doesn't name. So there is no caller to return a shortage to. The
      fatal accept path itself is as the goal says (`src/io/link.c:3203`).
      Verified.
    - *Fix:* "Three lists: shortage, environment (retried, and shown in the
      status), programming error. A listener that can't be set up is retried
      like one that fails later; amend `executor-contract-conformance`."

12. **MAJOR, engine-shortage. A failed submission can't be retried under today's
    executor contract.**
    - *Sentence:* "A shortage is retried with a delay, losing nothing".
    - *Why:* the contract doesn't say which records a failed `submit_and_wait`
      took, so building them again could send or write twice
      (`open/engine-submit-failure`). The ring executor keeps any enter error as
      permanent, `ENOMEM` included (`fail`, `src/io/uring.c:1256`), and `reap`
      does the same. The fix is a change of the public contract, of both
      executors, of the conformance suite and of every caller's own loop, whose
      records share the batch. A failed `PROVIDE` is fatal too
      (`src/io/loop.c:91`), but its ring is sized for every slab, so that one is
      a programming error. Verified.
    - *Fix:* "`submit_and_wait` reports how many records it took, in order. The
      ring, the simulation and `executor_conformance` change with it, and
      `vsr_io_run` offers the rest again, the caller's records included."

13. **MAJOR, several goals. Decisions are contradicted without being named.**
    - *Sentences:* `restart` "amends `decisions/recover-missing-log`";
      `storage-trouble`, "Amend `decisions/no-split-writes`."
    - *Why:* a builder is told to read `Rejected:` before reopening a choice, and
      these say the opposite. `restart`: `durable-floor` ("`CORRUPT`, which
      fences the replica"), `base-files` and `base-file-at-recovery` (a missing
      file fences), and `recover-missing-log`, which rejects "Treating a log
      with no valid superblock as empty". `storage-trouble`: the five of finding
      4, `snapshot-sync-and-drop` and `max-clients-admission` (the fence stays).
      `engine-shortage`: `executor-contract-conformance`. Verified.
    - *Fix:* name these in each goal.

14. **MAJOR, order. `storage-trouble` is too large for one branch and overlaps
    goals it doesn't wait for.**
    - *Sentence:* "After: backup-down, restart".
    - *Why:* it rewrites the store's write path, adds backpressure to the core
      and a step-down to the protocol, changes the public options and status,
      and closes five records. It edits the same timers in `src/transition.c` as
      `busy-loops` and `cold-start`, and the same open, file and status code in
      `src/io/store.c` and `src/io/loop.c` as `engine-shortage`. Inferred.
    - *Fix:* split it: `store-retry` (the store's writes, flushes and limits,
      `After: restart`), then `storage-step-down` (the primary, views and status,
      `After: store-retry, backup-down, busy-loops`). Give `engine-shortage`
      `After: store-retry`.

Checked and fine: renaming the log after it is created works with the
registered descriptor and with `O_DIRECT`, since the descriptor follows the
file. The store needs the snapshot module's directory slot, or one of its own,
for the fsync, and must wait for its open. A log whose identity can't be read
can't be told from another replica's, which is acceptable because it is renamed
and kept. The file-slot and dial-timeout facts are right, and the five records
of `storage-trouble` would be closed once findings 3 and 4 are mended.

## Angle 3: buildable, testable and complete

1. **BLOCKER, cold-start. It needs decisions that nobody has taken, and the
   plan says there are none.**
   - *Sentences:* "Open questions: None", against "Settle in the design, before
     any code: ... how a client is told that an operation it saw answered may
     be gone".
   - *Why:* four points change what vsr promises to its users, so a builder
     can't take them alone. (a) What a client and a causal read see after
     operations are lost. (b) The operator's call: its form, who may issue it,
     whether one node's word is enough, and what stops two halves of a group
     from each being told that the other is gone. (c) Whether a
     `VSR_DURABLE` group with more than `f` damaged logs may use that call; the
     goal says only that it "never does this by itself". (d) Whether the new
     messages raise `VSR_IO_WIRE_VERSION`, since the decoder refuses a frame of
     another version, so a group couldn't be upgraded node by node. Verified
     that no document settles them.
   - *Fix:* list the four under "Open questions" with a recommendation each, and
     make the cold-start design its own first goal, which the owner approves.

2. **BLOCKER, cold-start. The plan freezes the log format, and the round needs a
   new stored field.**
   - *Sentence:* "The log format and the pool's minimum size stay."
   - *Why:* the round needs a stored restart number (angle 1, finding 2), and a
     member that crashes during it must know which round it promised to. The
     stored hard state is five fields with no spare one: `view`,
     `last_normal_view`, `committed`, `state`, `role`
     (`src/io/wire.h:360`, 32 bytes by static assertion). Verified for the
     record; the need is inferred from angle 1.
   - *Fix:* "The log format stays, except that the hard state gains the restart
     number; `VSR_IO_STORE_FORMAT` rises", and say what happens to a log of the
     old format. Under `restart` it must not be set aside as damaged.

3. **MAJOR, cold-start. The core's harness can't run its checks, and its oracles
   forbid the right result.**
   - *Sentences:* "All members restart at once ... with disks intact", and
     "With `f` members down, the round never starts, under any schedule the
     seeded scheduler tries."
   - *Why:* in `memory_cluster` a crash drops every revision after the last SYNC
     (`mem_store_crash`, `tests/lib/memory.c:968`), and a replicated core issues
     no SYNC. Every replicated restart is thus an empty disk, and "intact"
     can't be expressed. Oracles S3, H9 and H10 abort when commitment goes back,
     a request runs at a second op or a history is cut, which is what losing the
     last operations does. W2 and W3 do the same over `io_world`. The scheduler
     keeps at most `f` members down, so it never tries an outage of the group.
     And the round needs every member's answer, so with one really down it
     can't start: that check can't fail. Verified.
   - *Fix:* "`memory_cluster` gains a crash that keeps a chosen part of the
     unsynced writes. The oracles S3, H9, H10, W2 and W3 start a new history at
     a reported restart. A new profile flag draws outages of the whole group.
     The round is checked with `f` members restarting, all of them reachable."

4. **MAJOR, several goals. The simulation can't make the faults that the checks
   name, and no goal adds them.**
   - *Sentences:* storage-trouble, "For each of ENOSPC, EIO and a hang ... on
     one backup"; engine-shortage, "fails each kind of record ... with each
     shortage errno".
   - *Why:* verified in the files named:

     | Missing | Today | Goal that should add it |
     | --- | --- | --- |
     | Disk faults for one node | `struct vsr_sim_disk_faults` holds for the whole world | storage-trouble |
     | A failed write that has no effect, per node | `IOW_FAIL` lets the write happen and changes only its result | storage-trouble |
     | A failed flush that loses the data | a failed FSYNC leaves the blocks dirty, and the next one makes them durable (`finish_fsync`, `src/sim/disk.c:749`) | storage-trouble |
     | A hang of any length on one node | `IOW_HOLD` works on chosen records, with 8 rules; random runs need a fault of the disk | storage-trouble |
     | Directory entries lost | FSYNC of a directory does nothing | restart (named there) |
     | Errnos other than `-EIO` | `faulty_executor` has only `-EIO`, short counts and delays, and none of them on a LINK chain | engine-shortage |
     | A damaged application image | `io_world` keeps the image in memory, not in a file | restart |
     | Commands of 40 KB | `IOW_COMMAND_MAX` is 1024 (`request_bytes` already exists) | random-io, if receive-stall goes |

     The third row matters most: the check of "the data is written again from
     memory before the next flush" passes without the fix.
   - *Fix:* put each row in its goal's Change. "A failed FSYNC in the simulation
     drops the unsynced blocks from what a crash keeps, and later flushes don't
     bring them back."

5. **MAJOR, random-io. The oracles and the final check fail on correct runs.**
   - *Sentences:* "each command executes once"; "everything reported durable
     before a crash is recovered after it"; "no replica fails itself ... because
     of a shortage"; "every crashed node starts again and catches up, and
     requests are answered, also with one member still down."
   - *Why:* (a) after a cold start a lost request may run again, at another op.
     (b) `vsr_io_store_status.durable` moves only on a SYNC, so under
     `VSR_REPLICATED` the second oracle compares almost nothing
     (`open/store-status-durable-replicated`). (c) The goal draws damaged files,
     and `storage-trouble` keeps damage found while running fatal, so a FAILED
     replica is sometimes right. (d) In a replicated group of three with one
     member still down, a second crashed member can't recover: it needs `q = 2`
     others that are NORMAL, and the new round needs the missing one. (e) Damage
     to more than `f` disks loses synced data. Verified against the goals and
     `docs/design/model.md`.
   - *Fix:* "Oracles restart at a reported cold start. Durability is checked
     against what the simulated disk had flushed. A replica may fail only with
     CORRUPT, after damage was drawn for its files, and is then restarted.
     Damage hits at most `f` members. The final check with one member down
     starts once all the others are NORMAL."

6. **MAJOR, random-io. The proof that the program works can't be carried out.**
   - *Sentence:* "Putting back either stall makes it fail."
   - *Why:* with the slab rule on main, `vsr_io_attach` refuses the pool that
     stalled (I ran it: -2, `ELIMIT`), so putting the receive stall back means
     undoing that rule too. "It" may also mean the few seeds of `make check` or
     a long campaign. Verified by running the first part.
   - *Fix:* "With any one of these put back, 1,000 seeds find it: the dead-backup
     wait, the unsynced directory, the missing rewrite after a failed flush, the
     fatal ACCEPT errno. The seed that finds it is written in the pull request."

7. **MAJOR, order. `After:` lines are missing, and one is needless.**
   - *Sentences:* cold-start, "After: restart, busy-loops"; engine-shortage,
     "After: receive-stall".
   - *Why:* (a) the operator's case of `cold-start` goes on with a member gone
     for good. Without `backup-down` that group commits but stops applying after
     `batch_entries` operations, so its check fails. (b) `cold-start` and
     `storage-trouble` both change who may become primary and the status, in
     `src/protocol.c`, `src/transition.c` and `include/vsr-io.h`, with no order
     between them. (c) `engine-shortage` sets the log's slot aside while
     `restart` rewrites how the log is opened, created and renamed. (d) The
     receive stall is fixed on main, so that wait has no purpose. (a) is verified
     in code, the rest inferred.
   - *Fix:* cold-start "After: backup-down, restart, busy-loops,
     storage-trouble"; engine-shortage "After: restart", or after the first half
     of `storage-trouble` if it is split (angle 2, finding 14).

8. **MAJOR, all goals. The documents they must change are at their size limit.**
   - *Sentence:* none; the plan doesn't mention it.
   - *Why:* `tools/docs check` runs at every delivery and refuses a document over
     40,960 bytes. Left today: `io/overview.md` 428 bytes, `testing.md` 834,
     `core/transition.md` 1,427, `core/replication.md` 1,682, `vsr-api.md` 2,367,
     `io/store-format.md` 2,765, `io/engine.md` 3,177. Nearly every goal adds a
     harness ability to `testing.md`, so goals built side by side would each
     split it in their own way and then conflict. Verified.
   - *Fix:* add a first, small goal that splits `testing.md` and
     `io/overview.md`, before all others.

9. **MAJOR, several goals. The sentences they make false are named only in
   `restart`.**
   - *Sentence:* "This reverses 'corruption fences the replica' in
     `docs/design/model.md`".
   - *Why:* the check finds broken citations, not false sentences, so a builder
     who isn't told leaves them. Verified places: `cold-start` makes false
     "Replicated mode cannot recover from loss of all" (`model.md:119`), the
     start table of `vsr-api.md` (from line 59), "Restart and persistence" in
     `protocol.md` and the oracles in `testing.md`. `storage-trouble` makes false
     `VSR_FAILURE_STORAGE` and the table of non-OK results (`vsr-api.md`,
     `vsr.h`), the comments of `on_write_error` (`vsr-io.h:952-989`),
     `io/store.md:545` and `:559` and `io/snapshot.md:555`. `backup-down` makes
     false the dead-backup citation in `model.md`. Closing a record also means
     removing each citation of it.
   - *Fix:* give each goal a "Documents" line with its places.

10. **MAJOR, engine-shortage. It claims four records that its Change doesn't
    mention.**
    - *Sentence:* "Closes `open/engine-submit-failure`,
      `open/uring-midbatch-flush-errors`, `open/engine-file-slots-undercounted`,
      `open/engine-failed-slot-clear`, `open/link-dial-no-entry-queue` ... and
      `open/link-accept-flood-orphans`."
    - *Why:* nothing in Problem or Change speaks of a failed slot clear, a dial
      that finds no link entry, the orphan table or a flush in the middle of a
      batch. `link-accept-flood-orphans` says "Either needs a decision", and
      `uring-midbatch-flush-errors` says "Closing it takes a choice". No check
      would show that any of the four is closed, and the record of the flood
      says the unit harness can't reproduce it. Verified.
    - *Fix:* a line of Change and one of Check for each. I'd choose to stop
      re-arming ACCEPT while no link entry is free, and to let the count of
      records taken (angle 2, finding 12) settle the flush.

11. **MAJOR, storage-trouble, restart, cold-start and random-io-clients. Ten open
    records bear on the two rules and have no goal.**
    - *Sentence:* "Not included ... and the remaining open records."
    - *Why:* they are the first rows of the table below. The worst are
      `engine-refused-request-holds-admission`, where malformed requests fill
      the client table and new clients are refused until a restart;
      `store-versions-sized-like-op-ring`, where view changes without a
      checkpoint fill a table and fail the replica; and
      `store-base-merge-before-pack`, where a CLIENT load fails `CORRUPT` while
      a restore waits, a wait that `storage-trouble` makes longer. The records
      say these were found by reading, with no test.
    - *Fix:* add each to its goal's `Closes` line, as in the table.

12. **MAJOR, random-io-clients. It is too large for one branch, and its model is
    wrong after a cold start.**
    - *Sentence:* "every history must be linearizable, and each client request
      executes at most once".
    - *Why:* it needs the store of `examples/kv.c` moved from
      `memory_cluster`'s callbacks to forwarded operations with images, clients
      on the simulated network (the library has no client transport, by
      `decisions/no-client-facing-surface`), a linearizability checker, client
      crashes and all of the membership changes. Both promises are false across
      a group restart that lost operations. A checker's cost also grows fast
      with the number of open requests, which the goal doesn't bound. Verified
      for the parts missing; the size is a judgement.
    - *Fix:* split it into `random-io-clients` and `random-io-members`, the
      second after the first. "A history is checked between cold starts. Each
      key is checked alone, with a stated bound on open requests."

13. **MINOR, several goals. Checks that are vague or depend on an unknown.**
    - `engine-shortage`, "Links come back within a set time": name it, for
      example the dial timeout plus the longest backoff. The simulation shows a
      hanging dial only if its `connect_timeout_ns` is set to about two minutes.
    - `busy-loops`, "or that the core has work to do": say "or that the next
      step issues an operation or changes state", else a spin counts as work.
    - `restart`, "Crash at each step": say "after each record the store and the
      snapshot module submit, and after each completion".
    - `storage-trouble`, "no operation lost" on all nodes: say "no operation
      that was answered".
    - `backup-down`, "If the seeded scheduler can complete SENDs to a dead member
      with RETRY": it can. It already completes one SEND in 32 that way, at
      random, for any member (`tests/fuzzy/scenario.c:917`). Drop the "If".

14. **MINOR, random-io. "Each bug it finds is fixed here if small" has no end.**
    - *Why:* the goal can't land while the program fails in `make check`, and the
      number of bugs is unknown. Inferred.
    - *Fix:* "The program lands first with the fault kinds that pass. A seed that
      fails becomes an open record with its replay command, and its own change."

### Open records that no goal covers

All 104 records were listed by kind and title. I read in full the bugs and the
records that bear on the two rules.

| Record | What it does to the rules | Where |
| --- | --- | --- |
| `engine-refused-request-holds-admission` (bug) | refused requests fill the client table until a restart | storage-trouble |
| `store-versions-sized-like-op-ring` (gap) | a full table fails the replica | storage-trouble |
| `store-base-merge-before-pack` (gap) | `CORRUPT` while a restore waits fails the replica | storage-trouble |
| `deferred-capture-stops-advertising` (bug) | a shortage of capacity stops a witness trimming, so its log fills | storage-trouble |
| `store-stray-clients-files` (gap) | each crash during a checkpoint can leave a file for good, so the disk fills | restart |
| `epoch-fence-stranded-by-normal` (bug) | a member stays in an old epoch until a restart; with one more down, a group of three stops | random-io-clients |
| `engine-run-drops-elimit` (gap) | the ready-made loop can't pass on the LIMIT that storage-trouble promises | storage-trouble, or say only callers with their own loop get it |
| `witness-stale-remote-anchor` (bug) | a witness stops trimming until the epoch changes, so its log fills | storage-trouble, as a small fix |
| `snapshot-drop-base-closes-under-cold-read` (bug) | a read through a reused slot can fail `CORRUPT` | restart, which changes the DROP |
| `snapshot-serve-damaged-file-raw` (gap) | a source with a damaged file fails each fetch until another source is picked; after a cold start there may be no other | cold-start |
| `store-status-durable-replicated` (gap) | nothing, but an oracle of random-io needs it | random-io |
| `decide-route-compares-older-entry` (bug) | nothing stops, but a valid request is answered INVALID | random-io-clients, which can meet it |
| `engine-refused-request-no-reply` (gap) | the client times out | can wait: only for malformed requests |
| `store-foreign-base-uncovered-record` (question) | would be `CORRUPT` if the core can do it, which isn't settled | can wait: random-io would show it |
| `engine-pool-reserve-held-slabs`, `engine-reattach-larger-leases`, `link-paused-stream-runs` (gaps) | internal work waits or retries | can wait: they end once the caller lets go, or the stream is tried again |
| `core-retire-client-incarnation` (gap) | the client table never empties | can wait: the plan excludes it and LIMIT is the answer |
| `engine-stopped-queued-events`, `stream-caller-reaches-library-stream`, `snapshot-read-longer-than-asked`, `snapshot-serve-busy-answers-failed`, `link-handshake-no-node-error`, `link-rejected-message-received-time`, `uring-baseline-unchecked-features`, `uring-files-update-offset-wrap` (bugs) | none | can wait: caller misuse, shutdown, reporting, a retry that works, or an unsupported kernel |
| `sim-corrupt-flips-cancel`, `sim-ephemeral-port-exhaustion` (bugs) | none, in the simulation only | can wait: the second needs 25,536 bound ports on one node |

Records that a goal claims without meeting them: `catchup-election-timeout`
(angle 1, finding 10); `recovery-deadline-spin` and `transfer-deadline-spin` in
part (angle 1, finding 11); the four of finding 10 above; and `engine-submit-failure`
until the executor's contract changes (angle 2, finding 12).

Checked and fine: the random tests can be fast enough for `make check` (all of
`tests/integration/engine` took 1.0 s here, and 20 core seeds with every flag
took 3.2 s); `IOW_NODES` is 5, enough for `random-io`; a crash that keeps every
written block exists in the simulation (`unsynced_keep_ppm`); both tests in
`XFAIL_TESTS` have a goal; `backup-down` and `busy-loops` can be built side by
side.
