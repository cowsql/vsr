# `examples/` holds real-world examples, which only their own make target builds

Governs: `Makefile.am`, `examples/README.md`, `examples/kv-loopback`, `.github/workflows/jepsen-job.yml`

A program in `examples/` is an application of the public API, written to be read
by people who want to build their own. It links `src/libvsr.a` and includes
`include/*.h`, its own headers and the system's. Its own compiler flags name
neither `src/` nor `tests/`, so that an include of either doesn't compile.

The temporary `--enable-jepsen-progress-trace` comparison build is an
exception: it uses the private trace buffer to time the library's passive
observations. The ordinary example build still sees only public headers.

It is listed in `EXTRA_PROGRAMS`, so `make examples/kv` builds it, `make clean`
removes it and `make dist` ships its sources. `make`, `make check`,
`make check-build` and `ci.yml` don't build it. A script beside it,
`examples/kv-loopback`, builds nothing and tries it on request. `make format` and
`make shellcheck` cover the directory like any other.

The shared Jepsen job builds it (or reuses the first comparison batch's
binary) and runs the script, then the Jepsen test in `tests/jepsen/`.
`jepsen.yml` calls it for fault-free runs on all but docs-only pull requests.
`jepsen-faults.yml` calls it for fault runs on pull requests
that touch the example, the Jepsen test or a Jepsen workflow. Both also run
nightly and by hand.

Why: an example shows a whole process, with real sockets, files and signals. The
tests show the library's parts, over harnesses that see inside them, and that is
what each pull request has to prove. An example would add to every build and
prove little more.

The price: the default build and `make check` do not catch example breakage.
A library-only pull request sees it in its own fault-free Jepsen job; that
pull request does not run the fault plan.

Rejected:

- Programs of `check_PROGRAMS`: built by every `make check`, and run by it, with
  real rings and locked memory that they would share with the tests.
- Narrated demonstrations of the core in `examples/`: they run in memory over the
  tests' harnesses, so they are tests (`tests/walkthroughs/README.md`).
