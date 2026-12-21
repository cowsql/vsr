# The example group can stall after its peer partition heals

Kind: bug
Affects: `examples/kv-server.c`, `tests/jepsen/src/vsr/kv.clj`, `.github/workflows/jepsen-faults.yml`

The 60 s `partition` run in `jepsen-faults.yml` can stop committing and
keep changing views after its peer cuts are lifted. This is a liveness
failure in the tested window, not an Elle anomaly or a crash. It appeared
in two of three hosted partition-only runs checked during integration:
[runs 50695328360](https://github.com/cowsql/vsr/actions/runs/50695328360)
and [50699654817](https://github.com/cowsql/vsr/actions/runs/50699654817)
each had zero recovery successes and 20 timeouts; the partition-only run
in [50696832063](https://github.com/cowsql/vsr/actions/runs/50696832063)
passed. The pause-only and combined runs in these jobs passed.

In the [fault archive for run 50699654817](https://github.com/cowsql/vsr/actions/runs/50699654817/artifacts/17396007638),
see `store/ci.gJSCXm/1/store/kv/2026-12-21T00:17:13.443412455Z/`:

- In `history.edn`, the last `:ok` is at 36.695 s. A `:majorities-ring`
  cut drops `n1` → `n2`, `n2` → `n3` and `n3` → `n1` from 39.115 s
  until timed healing starts at 56.829 s. There are 40 timeouts and no
  successes in that window. The final `:one` cut isolates `n3` at 57.369 s;
  the history records `:final-stop-partition :network-healed` at 61.861 s
  (entry 11379), after the nftables deletion succeeds in all three namespaces.
  There are no further fault starts.
- `results.edn` reports `:recovery` false: from the 76.861 s invocation cutoff,
  zero `:ok`, zero `:fail`, 20 `:info` and zero incomplete. For example,
  client 103 starts at 76.892 s and reports `:info` with `timeout` at 81.903 s
  (entries 11431 and 11450). The whole-run counts are 5,617 `:ok`, zero
  `:fail` and 113 `:info`. The other checker parts pass.
- Each `n*/server.log` ends in view 28, primary 2, committed 5623. The logs
  show repeated view changes without another commit and all three exit 0
  after SIGTERM. The logs have no timestamps; use the history for times.

The fault targets leave the outer clients unfiltered. A separate live UDP
probe of the same namespace Net observed the cuts and successful heals for
`:one` and `:majorities-ring`.

Of the ten partition trials in [run 50774520020](https://github.com/cowsql/vsr/actions/runs/50774520020),
eight have readable results. Two missed the 15 s recovery bound: one had no
new commit in the 25.8 s observed after the heal; the other's first new
commit came 21.9 s after the heal.

In the trial with no new commit, replicas decoded calls and votes in all six
peer directions across views 8 to 33, but none queued a `START_VIEW` after
the heal. A silent TCP direction does not explain that stall. Decoding a
vote does not show that the replica accepted it. The cause is unknown.

To close this, isolate the cause, fix it with a regression test, and make the
partition-only plan strict again. Do not extend the settle time just to hide
the failure.
