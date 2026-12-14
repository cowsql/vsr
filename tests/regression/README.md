# Regression tests

Reserved for focused reproductions of actual bugs. Name tests after the
behavior, reference the issue or invariant, and retain minimized fault traces
or fuzz inputs beside the reproducer. Register executable regressions in
`check_PROGRAMS`/`TESTS` so they run under `make check` and sanitizers.

A test's purpose and origin live in its header comment: the replay command,
review or harness it came from, and the behavior it pins. No table here lists
the tests; `Makefile.am` and the headers do.

A test that reproduces an open bug is listed in `XFAIL_TESTS` in `Makefile.am`
and has exactly one open record under `docs/design/open/` whose `Test:` line
names it (`docs/design/README.md` "Open problems"). The change that fixes the
bug deletes the record and takes the test out of `XFAIL_TESTS`.
