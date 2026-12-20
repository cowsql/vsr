# Interfaces for the Jepsen goal

The draft is `jepsen-partitions-pauses.md`. These names join its parts within the goal; the public interfaces are the CLI and the workflows described in the draft.

## Node controls

`vsr.kv.nodes/net` is the instance of `jepsen.net/Net` for the three names in `vsr.kv.nodes/addresses`. `vsr.kv.db/->Servers` keeps its zero-argument constructor; the same DB instance also satisfies `jepsen.db/Pause`. Use the combined package from Jepsen 0.3.16, not a local scheduling or partition algorithm. Default packet filter: nft (Debian package `nftables`); if namespace probes show iptables is needed instead, report that to the goal so the workflow package and guide agree. Unsupported shaping must not pretend to work.

## Generator and checker

`--nemesis partition,pause` selects a set of fault names (`:faults`, keywords) independent of the test map's `:nemesis` component. `checker/checker` keeps taking the options map. The composer of phases and the recovery checker share responsibility for an observable end: the checker must be able to identify *successful completions of the final generator's operations for every enabled fault*, not an ordinary in-load stop, final invocation, guessed timestamp or wall clock. On Jepsen 0.3.16, both halves of a nemesis call are `:info`. Only the final generator uses `:final-stop-partition` (completion value `:network-healed`) and `:final-resume` (completion value maps every test node to `:resumed`). The inclusive invocation cutoff is the latest required successful completion time plus settle. Keep one stream of distinct append values across phases. Nothing in the fault-free generator/check contract depends on a nemesis marker or recovery minimum.

## Workflow interface

`jepsen-job.yml` takes `runs` (string, one line per run: `none`, `partition`, `pause`, or `partition,pause`, optionally followed by whitespace and the existing slug of a record in `docs/design/open/` for a fault run), `time-limit` (positive seconds, number), `artifact-name` (string). Unmarked is strict. Do not waive a cluster failure with the same numeric status as a checker refusal. Keep a distinct fresh witness inside each cluster command of the inner Jepsen verdict. Summarize marked passes as well as refusals, name the record. Surface per-run outcome counts and time-correlated evidence from the history/logs in readable CI output so the coordinator can report what the runs demonstrate. An unmarked strict failure must not erase the logs of the run.

## Integration

Do not change service code, the cluster script, default build, `make check`, or ci.yml. Keep `EXTRA_DIST` current for every new distributed file. No pre-emptive expected failures. An observed library defect gets the evidence, record, selective marking and report described in the draft; wiring bugs get fixed. Full-group negative controls are temporary experiments, never permanent deliberate damage to cleanup.
