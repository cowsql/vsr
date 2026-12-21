# Start a transfer after the committed prefix, so that a view change can finish

Build this on current `main` (read at 65f7b5a3ae597fd2b0382a2b1f072713b3dfe945). Read AGENTS.md, DESIGN.md and CODING.md first, then `docs/design/core/transfer.md`, `docs/design/core/transition.md` and `docs/design/open/jepsen-partition-recovery.md`.

## What it is for

After a network partition heals, the group of `examples/kv` can go on changing views without ever electing a primary. This goal fixes that in the library, with a regression test, and makes the partition run of Jepsen strict again.

## The cause

Three things together, all in the core:

1. **A new primary rereads its whole log.** `snapshot_phase` in `src/transition.c` starts the fetch cursor at the later of both log begins, or past the published checkpoint. Only a warmed learner starts past `stable_commit`. So every entry since the last checkpoint is loaded and compared again, `batch_entries` at a time, one chunk after another, even if no member is missing anything.
2. **Its time is fixed.** The new primary's transfer isn't renewed (decisions/transfer-renews-election). After `view_timeout_ns` the next view starts.
3. **The next view starts from the beginning again.** Nothing that was compared counts.

Once the log since the last checkpoint takes longer than `view_timeout_ns` to reread, no view change can finish. `examples/kv` takes no checkpoints (`checkpoint_interval` is 0), so its log only grows. Any application with a long enough checkpoint interval can meet this, and it needs no partition: the death of a primary is enough.

### Evidence

**In the core alone**, with the harness `tests/lib/memory_cluster` and the program at the end of this draft. Three members hold the same committed log, then the primary is cut off. One tick is one I/O or one hop; the view timeout is 1000 ticks, four entries a batch, no checkpoint:

| Log entries | Ticks from the new view to its primary | Loads |
| --- | --- | --- |
| 96 | 53 | 45 |
| 400 | 205 | 197 |
| 800 | 405 | 397 |
| 1200 | 605 | 597 |
| 1600 | 805 | 797 |
| 2000 | no primary in 20 views | 8964 |
| 2400 | no primary in 20 views | 8964 |

This was measured at a305d34, older than `main`. `docs/design/core/transfer.md` on `main` still gives the same rule for the cursor and still lists the fixed timer under "Known limits". Measure it again on `main` first.

**On GitHub**, Actions run 50812736040, ten partition trials: nine passed, one failed (batch 2, trial 3: first new commit 23.1 s after the heal). In that trial the primaries had their quorum of votes in 21 views and selected a log in all 21, but installed only 2. Of the waits that a view change cut short, 14 were for a load and 7 for a fetch. Waits for a store were at most 0.02 s in all, and none was for room. The log had 5218 entries. In batch 2, trial 5, with 9654 entries, one view of six was installed, 0.9 s after it was called.

## The fix

A transfer that doesn't rebuild starts no earlier than `stable_commit + 1`, for a new primary, a backup after START_VIEW and a catch-up, as it already does for a warmed learner. A recovery, an epoch transfer and any rebuilding transfer keep today's rule.

**Why it should be safe.** Every history that a quorum selects holds every committed entry, so it can't differ from this replica's log at or below the replica's own `stable_commit`. `select_best` already refuses an offer that doesn't reach past the committed floor.

Tried in a scratch copy at a305d34 as a change of one condition: 8 ticks and no load at each length tried (400, 1600, 2000 and 2400 entries). Of the 13 existing test programs run with it, 11 passed, `tests/fuzzy/cluster` among them.

**What to look at before trusting it:**

- **`proposed_boundary`.** `append_chunk` sets it from a RECONFIGURE anywhere in a chunk, matching entries included. An entry that is now skipped no longer sets it. Show that a committed RECONFIGURE whose epoch hasn't started yet is still handled, with a test.
- **Witnesses**, which may hold a trimmed log and an anchor instead of a checkpoint of their own.
- **`VSR_DURABLE` after a restart**, and `VSR_REPLICATED` after a crash: which `stable_commit` the replica has, and that a replica that lost its state is always in a transfer that keeps today's rule.
- **The local checkpoint** and `readable_begin`, when they lie past or before `stable_commit`.

If one of these breaks the argument, narrow the rule to the cases where it holds. If a new primary can't be among them, stop and ask, with the evidence.

## Two tests that need a new setup

Both pass on the unchanged code and fail with the change, because their scenario counts on a transfer rereading committed entries. Neither shows wrong behaviour. Keep what each one proves:

- `tests/integration/view_change_edges.c`, `lowest_source_wins`: expects a GET_LOG for a log whose one entry is committed everywhere. Give the new primary something that it really lacks.
- `tests/regression/transfer_anchor.c`: waits for a comparison LOAD on a witness whose log is all committed. Give the witness an uncommitted entry to compare.

## The regression test

In `tests/regression/`, over `tests/lib/memory_cluster`, under `make check`. It fails without the fix.

- The log since the last checkpoint is longer than the old rule could reread within the view timeout. Then the primary is cut off, and a new one must be NORMAL in the first view that is called.
- The loads and fetches that a view change makes don't grow with the committed log: compare two lengths.
- A new primary that really lacks entries still gets them, and only them.
- Keep it short: a small `view_timeout_ns` needs only a few hundred entries.

## Jepsen

- The mark `jepsen-partition-recovery` goes from **every** partition run in `jepsen-faults.yml`, the two `partition-baseline` jobs included. This goal's pull request then has to pass eleven strict partition runs to land.
- `docs/design/open/jepsen-partition-recovery.md` goes. The means to mark a run stays.
- **The tracing and the two baseline jobs stay in this goal**, since they show whether the fix works on a real network. A small goal right after it removes them, with their exception in `docs/design/decisions/examples-outside-make-check.md`.

## Documents

- `docs/design/core/transfer.md`: the cursor's rule, and "Known limits", which should say what still bounds a new primary's transfer: the entries it lacks, and no longer the length of the log.
- A decision record for the new rule, with the argument for its safety and what was rejected: renewing the new primary's timer (the group has no primary meanwhile, and the work still grows with the log), a longer timeout, and checkpoints in `examples/kv` (that hides the bug from the one test that found it).
- `docs/protocol.md` and the comments in the code, wherever they say that a transfer compares from the start of the log.

## What doesn't change

- The wire format, the rules on views and votes, and the public headers.
- `view_timeout_ns` and the other settings of `examples/kv`, and its lack of checkpoints.
- The checker: 15 s to settle, 10 s of recovery, every transaction `:ok`.

## How to check the whole

- The regression test fails with the fix taken out and passes with it. `make check`, the seeded campaigns and `tools/docs check` pass.
- On the goal's pull request, all of `check`, the fault-free Jepsen job, the fault job and both `partition-baseline` jobs are there and pass, with no run marked.
- In the ten receipts, views selected and views installed agree but for a view that a real cut ended, and the time spent waiting for loads and fetches no longer grows with the log. This says more than the ten passes do: about one trial in six failed before, so ten could pass by luck.

## What is left after it

A new primary that itself lacks many entries still has only one `view_timeout_ns` to fetch them. It keeps what it stored, and the next view gives the turn to another member, which in a group of three with one member behind lacks nothing. Report it if a hosted run shows this happening.

If the partition run finds another defect: write its open record with the evidence, mark only the run that finds it, and report it. The stall described here may not be left marked.

## Open questions

None.

## The program behind the table

A starting point for the regression test, not a finished one. It takes the number of entries as its argument.

```c
#include "config.h"
#include "lib/check.h"
#include "lib/memory_cluster.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* One tick: every I/O and every hop that was pending at its start ends. */
static struct mem_cluster *c;
static struct mem_node *n[3];
static uint64_t now, loads[3], gets;
static int cut = -1;
static struct vsr_status st(int i){struct vsr_status s;vsr_get_status(mem_node_core(n[i]),&s);CHECK(s.failure.code==0);return s;}
static void drain(int i){while(mem_node_event(n[i],NULL).flags&VSR_UPDATE_MORE);}
static void tick(void){
    size_t ef[3], ms=mem_cluster_messages(c);
    now++;
    for(int i=0;i<3;i++) ef[i]=mem_node_effects(n[i]);
    for(size_t k=0,j=0;k<ms;k++){uint64_t to;const struct vsr_message*m=mem_cluster_message(c,j,&to);
        if(cut>=0&&((int)to-1==cut||(int)m->from-1==cut)){mem_cluster_drop(c,j);continue;}
        if(m->type==VSR_MSG_GET_LOG)gets++;
        if(!mem_cluster_deliver(c,j))j++;}
    for(int i=0;i<3;i++){
        for(size_t k=0,j=0;k<ef[i];k++){uint32_t t=mem_node_effect(n[i],j)->type;
            if(mem_node_complete(n[i],j,VSR_IO_OK)){if(t==VSR_OP_LOAD)loads[i]++;}else j++;}
        for(int a=0;a<1000&&mem_node_time(n[i],now).consumed==0;a++);
        drain(i);}
}
static void req(uint64_t cl,uint64_t num){struct vsr_span s={"x",1};struct vsr_blob b={&s,1,1,0};
    struct vsr_request r={{{cl,1},num},0,VSR_REQUEST_COMMAND,0,&b};
    struct vsr_event e={VSR_EVENT_REQUEST,0,cl*1000000+num,&r,1};for(int a=0;a<200&&mem_node_event(n[0],&e).consumed==0;a++)tick();drain(0);}
int main(int argc,char**argv){
    uint64_t N=argc>1?strtoull(argv[1],0,0):500; uint64_t T=1000;
    static const struct vsr_member m[3]={{1,VSR_MEMBER_FULL,0},{2,VSR_MEMBER_FULL,0},{3,VSR_MEMBER_FULL,0}};
    const struct vsr_membership g={0,m,3,1};
    c=mem_cluster_create();
    for(int i=0;i<3;i++){struct vsr_options o=mem_options((uint64_t)i+1,&g);
        o.durability=VSR_REPLICATED;o.view_timeout_ns=T;o.heartbeat_ns=50;o.retry_ns=100;o.transfer_timeout_ns=2000;
        o.checkpoint_interval=0;o.limits.batch_entries=4;o.limits.log_cache_entries=12;o.limits.transfers=2;
        n[i]=mem_cluster_add(c,&o);}
    for(int k=0;k<5;k++)tick();
    for(uint64_t k=1;k<=N/8;k++){for(int w=0;w<12;w++)tick();for(uint64_t cl=1;cl<=8;cl++)req(cl,k);
        for(int w=0;w<200&&st(0).committed<k*8;w++)tick(); CHECK(st(0).committed>=k*8);}
    for(int k=0;k<300;k++)tick();
    for(int i=0;i<3;i++)CHECK(st(i).committed==N/8*8&&st(i).applied==N/8*8);
    memset(loads,0,sizeof loads);gets=0;
    uint64_t t0=now; cut=0; uint64_t start=0,seen=0;
    while(now-t0<20*T){tick();
        for(int i=1;i<3;i++){struct vsr_status s=st(i);
            if(s.view>seen){seen=s.view;start=now;}
            if(s.view>0&&s.state==VSR_STATE_NORMAL&&s.primary==(uint64_t)i+1){
                printf("log %5lu: primary after %6lu ticks, in view %lu, %lu ticks after that view began; loads %lu, GET_LOG %lu\n",
                  N/8*8,now-t0,s.view,now-start,loads[1]+loads[2],gets);mem_cluster_destroy(c);return 0;}}}
    printf("log %5lu: NO PRIMARY in %lu ticks; views reached %lu; loads %lu, GET_LOG %lu\n",N/8*8,20*T,seen,loads[1]+loads[2],gets);
    mem_cluster_destroy(c);return 0;}
```
