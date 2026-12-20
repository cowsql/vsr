# `examples/` holds real-world examples, which only their own make target builds

Governs: `Makefile.am`, `examples/README.md`, `examples/kv-loopback`

A program in `examples/` is an application of the public API, written to be read
by people who want to build their own. It links `src/libvsr.a` and includes
`include/*.h`, its own headers and the system's. Its own compiler flags name
neither `src/` nor `tests/`, so that an include of either doesn't compile.

It is listed in `EXTRA_PROGRAMS`, so `make examples/kv` builds it, `make clean`
removes it and `make dist` ships its sources. `make`, `make check`,
`make check-build` and `ci.yml` don't build it. A script beside it,
`examples/kv-loopback`, builds nothing and tries it on request. `make format` and
`make shellcheck` cover the directory like any other.

One job builds and runs it, that of `.github/workflows/jepsen.yml`: the script,
then the Jepsen test of `tests/jepsen/`. It runs every night, and on pull
requests that change `examples/`, `tests/jepsen/` or the workflow.

Why: an example shows a whole process, with real sockets, files and signals. The
tests show the library's parts, over harnesses that see inside them, and that is
what each pull request has to prove. An example would add to every build and
prove little more.

The price: a pull request that changes the library can break an example and
nobody sees it there, but only in the next night's run. That is accepted.

Rejected:

- Programs of `check_PROGRAMS`: built by every `make check`, and run by it, with
  real rings and locked memory that they would share with the tests.
- Narrated demonstrations of the core in `examples/`: they run in memory over the
  tests' harnesses, so they are tests (`tests/walkthroughs/README.md`).
