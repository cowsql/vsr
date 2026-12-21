# Make the Jepsen workflows start again

Build this on current `main` (read at abbdef7e4f702018f63e4524a24ff69fdb9a6f6a). Read AGENTS.md, DESIGN.md and CODING.md first.

## What it is for

Since pull request #358, no Jepsen job seems to start on a pull request. #358 and #359 both change `examples/` and `.github/workflows/jepsen-job.yml`, so both Jepsen workflows should have run on them. Their head commits show only the `check` job. The head commit of #357, just before, shows all four Jepsen jobs.

Nothing went red, because a workflow that GitHub can't load makes no check. Every pull request now lands without the end-to-end run, and the nightly run is very likely gone too.

## The likely cause

In `.github/workflows/jepsen-job.yml`, #358 added this to the `env` of the step `Run Jepsen plan`:

```yaml
SETUP_OK: ${{ success() }}
```

GitHub allows `success()` only in an `if`. In a step's `env`, `hashFiles` is the only function of that kind. The expression makes the whole file invalid, and `jepsen.yml` and `jepsen-faults.yml` both call it. This comes from reading the file and GitHub's rules; nobody has read GitHub's own error message.

## What changes

1. **The expression.** `${{ job.status == 'success' }}` gives the step the same value in a place where GitHub allows it. The step's `if` stays as it is.
2. **A guard.** The `check` job of `ci.yml` runs `actionlint` over `.github/workflows/`, from a pinned release checked against its SHA-256, as `jepsen-job.yml` does for Leiningen. It runs on every pull request, documentation-only ones too, whatever the earlier steps did. Turn off its shellcheck part if that would mean unrelated edits.
3. **The open record.** `docs/design/open/jepsen-partition-recovery.md` still says that nothing tells transport from protocol. Bring it up to what the ten trials of Actions run 50774520020 showed:
   - two of the eight readable trials failed: one never committed again within 25.8 s of the heal, the other committed first after 21.9 s, against 15 s allowed;
   - in the first one, calls and votes were decoded in all six directions in views 8 to 33, and no START_VIEW was queued after the heal. So a silent TCP direction doesn't explain it;
   - that a vote was decoded doesn't say that it was accepted. The cause is unknown.

   Give these as evidence for the bug, in the record's own form, not as a history of the work.

## What doesn't change

- No file under `src/`, `include/` or `examples/`.
- The temporary tracing, its two `partition-baseline` jobs and the mark on the partition run stay. Their totals have never been produced on a hosted run, since the change that adds them is the one that stopped the workflow. This goal's own pull request is what produces them. The goal that fixes the stall removes them.
- What the workflows run, and when.

If code from #358 fails now that it runs on a hosted machine for the first time (`run-ci`, `ci-report.clj`, the `nm` and `strings` check of the ordinary build), fix that here. A failure in the library is not for this goal: report it.

## How to check it

- `actionlint` refuses `jepsen-job.yml` as it is on `main`, naming `success`, and accepts it after the fix. If it accepts the file as it is, the likely cause above is wrong: find the real one before going on.
- The pull request into `main` shows these jobs: `check`, the fault-free Jepsen job, the fault job and both `partition-baseline` jobs. **Seeing them there is the proof. A green result with only `check` is the failure this goal is about.**
- Both baseline jobs end with the compact receipts for their five trials.

## What to report

For each of the ten trials: passed or failed, the time from the heal to the first new commit, and the post-heal totals of each server (votes, selected, installed and NEW; and each wait reason with its duration). Copy them as they are. Don't choose a cause or a fix from them.

## Later, not part of this one

The goal that finds the stall's cause, fixes it with a regression test, removes the temporary tracing and its exception in `docs/design/decisions/examples-outside-make-check.md`, and makes the partition run strict again.

## Open questions

None.
