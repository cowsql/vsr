# Development

Public headers go in `include/`, private C code in `src/`, and all tests in
`tests/`, the runnable walkthroughs of the core included. `examples/` holds
applications of the public API. The library builds
into `src/libvsr.a`, which `make install` installs with the four public headers
(`vsr.h`, `vsr-io.h`, `vsr-sim.h` and `vsr-client.h`) and `vsr.pc` for
`pkg-config`.

The core (`src/*.c`) depends on nothing beyond `memcpy`, `memmove`, `memset`,
`memcmp`/`bcmp` and the stack protector; check with `nm -u src/*.o` in a
`--disable-sanitize` build directory. The rest of the archive depends on libc
and the compiler runtime alone. The I/O layer borrows a caller-owned ring;
its translation kit uses the kernel header vendored in `src/io/uapi` and
needs no io_uring library to build. Linux >= 6.18 is the runtime baseline.
The kit does not probe, create, submit to, wait on, reap or close a ring.
On an older kernel, a missing operation or registration fails when first
used. Prep can make system calls for `GETDENTS` and for `PROVIDE` when its
cached buffer-ring head leaves too little room. The application supplies the
engine seed; the registrar supplies only buffer-region and provided-buffer-ring
registration. The executor interface in `vsr-sim.h` drives records for tests.
Its Linux implementation, `tests/lib/uring_executor`, owns real rings for
integration tests and is not part of the archive. The simulation allocates
with `calloc` and `realloc`; the engine and core allocate nothing.

## Build

From Git, use Autoconf >= 2.69, Automake >= 1.16, GNU Make, and a C11 compiler.
Clang is the default; override it with `CC=gcc`. No Libtool or external test
framework is needed. `./bootstrap` runs `autoreconf --install --force` to
generate `configure`. Install tools directly on Debian/Ubuntu:

```sh
sudo apt-get install autoconf automake make clang clang-tools clang-format \
  clang-tidy llvm libclang-rt-dev gcc bear cppcheck valgrind shellcheck
```

`make check` needs only `autoconf automake make clang libclang-rt-dev`, the
packages CI installs; `libclang-rt-dev` holds the sanitizer and libFuzzer
runtimes. The rest serve the checks below: `clang-tools` gives `scan-build`,
`llvm` gives `llvm-cov` and `llvm-profdata`.

From the repository root:

```sh
./bootstrap
mkdir -p build/asan
cd build/asan
../../configure --enable-werror
make -j"$(nproc)" check
```

Defaults are `-g3`, strict warnings, frame pointers and supported stack/linker
hardening. The library builds at `-O1`, and the tests at `-O0`, which compiles
them several times faster but runs a test's own code slower.
Setting `CFLAGS` replaces `-g3` and both levels: for a long seeded campaign or
`make fuzz`, configure a separate directory with `CFLAGS='-O1 -g3'`.

Compiler probes enable extra checks for bounds, conversions, uninitialized
values, format strings, lifetimes and suspicious control flow. GCC also enables
`-fanalyzer`; Clang analysis runs via `make analyze`. Optimized builds enable
libc fortification, including level 3 where supported.
Include generated `config.h` before system headers in implementation files.
The size-arithmetic helpers in `src/checked.h` are declared `warn_unused_result`
and `nonnull`: callers must check the result and pass a non-null output.
User `CC`, `CFLAGS`, `CPPFLAGS` and `LDFLAGS` are respected. ASan and UBSan are
enabled by default for the library and every executable test layer. Violations
fail the test. Warnings-as-errors are opt-in; CI enables them.
Use `make V=1` for commands.
Use separate build directories for different flags; rebuild after changing them.

| Configure option | Purpose |
| --- | --- |
| `--enable-werror` | Fail on compiler warnings |
| `--enable-sanitize` | ASan + UBSan, with fatal diagnostics (default) |
| `--disable-sanitize` | Explicitly opt out for Valgrind or release builds |
| `--enable-sanitize=KIND` | One of `address`, `undefined`, `integer`, `address,undefined`, `address,undefined,integer`, `thread` or `memory`; configure refuses any other |
| `--enable-sanitize=address,undefined,integer` | Also check unsigned overflow and integer conversions with Clang |
| `--enable-sanitize=memory` or `thread` | Separate MSan or TSan build |
| `--enable-fuzzing` | libFuzzer, including library instrumentation; needs Clang and `address,undefined` (optionally `,integer`), which it selects when sanitizers are disabled |
| `--enable-coverage` | Clang source coverage |
| `--disable-hardening` | Disable stack/linker hardening |

The other options take only `yes` or `no`. Configure fails, rather than
dropping a check, when the compiler cannot build and link the selected flags
and runtimes; `config.log` says why.

MSan needs instrumented dependencies. The library starts no threads; only the
I/O integration tests that start their own give TSan races to find.
These runtimes require a compatible host address-space layout.
See the upstream [sanitizer documentation](https://clang.llvm.org/docs/UsersManual.html#controlling-code-generation).
For an optimized GCC build, configure a fresh directory with
`CC=gcc CFLAGS='-O2 -g -DNDEBUG'`. GCC's warnings and analyzer differ from
Clang's; `--enable-werror` is held to the Clang build that CI runs.

## Development checks

Run these in a Clang build directory. For `check-valgrind`, configure a separate
directory with `--disable-sanitize` because Valgrind and ASan cannot be combined:

```sh
make check-build           # build the library and the tests; run nothing
make format-check
make format                # apply the checked-in style
make compile-commands      # clean rebuild through Bear
make lint                  # format-check, shellcheck, tidy, cppcheck
make check-docs            # tools/docs check: the design tree's coverage, limits, links, records
make analyze               # clean rebuild with Clang Static Analyzer
make check-valgrind        # full leak and origin checks; no sanitizers
make distcheck             # build/test/clean a source distribution
make benchmark             # tests/benchmark/core; use --disable-sanitize
make examples/kv           # the key-value service; nothing else builds it
```

`make examples/kv` builds the service of
[examples/README.md](../examples/README.md) outside the default build and
`make check` (decisions/examples-outside-make-check). A library-only pull request
still sees example breakage in the fault-free Jepsen job. From the build
directory, `../../examples/kv-loopback` tries it with three servers on loopback.
It needs a ring, and exits 77 without one.

The Jepsen test runs the same service on three network namespaces and checks
that its history is strictly serializable. It needs Java 21 or later, Leiningen
and Graphviz. From the repository root, with the service built:

```sh
cd tests/jepsen
lein test                  # checker, generator and control fixtures; no servers
classpath=$(lein classpath)
./cluster "$(command -v java)" -Djava.awt.headless=true \
  -Dclojure.compile.path=/dev/shm/classes -cp "$classpath" \
  clojure.main -m vsr.kv test --kv ../../build/asan/examples/kv
```

[tests/jepsen/README.md](../tests/jepsen/README.md) says when that needs `sudo`,
what the options are and what a run leaves behind.

`lint` runs four targets that also run alone. `format-check` and `format` cover
the C sources under `include/`, `src/`, `tests/` and `examples/`, except the
vendored `src/io/uapi`; `shellcheck` checks `bootstrap`, `tools/docs`,
`tests/jepsen/cluster` and `examples/kv-loopback`;
`tidy` (clang-tidy) and `cppcheck` read `compile_commands.json`, so run
`make compile-commands` first.

`make check-unit`, `make check-integration`, `make check-regression`,
`make check-fuzzy` and `make check-walkthroughs` run one test layer;
`check-fuzzy` runs the seeded scheduler of the core, `tests/fuzzy/cluster`,
`tests/fuzzy/cluster_extended`, `tests/fuzzy/cluster_late_votes`,
`tests/fuzzy/cluster_late_membership` and `tests/fuzzy/cluster_room`, and that
of the io_uring host, `tests/fuzzy/iocluster`.
`make check TESTS='tests/unit/store'` runs the programs named. The tests in `XFAIL_TESTS` in `Makefile.am` reproduce open bugs and are
expected to fail; one that passes is reported as `XPASS` and fails the run.
A seeded fault campaign is `./tests/fuzzy/cluster SEED 1 STEPS quiet PROFILE
SEEDS` from the build directory; profiles, flags, and replay are described in
the [test layout](../tests/README.md).

Run `compile-commands` and `analyze` sequentially: both clean the build.
Regenerate `compile_commands.json` after changing flags or adding files.
Point clangd at it with `--compile-commands-dir=build/YOUR_BUILD`.
LLVM tools are located through Clang so Debian's versioned packages work;
commands can be overridden, e.g. `make tidy CLANG_TIDY=clang-tidy-21`.
Older Valgrind versions may need `CFLAGS='-O1 -g -gdwarf-4'`.

In a separate build configured with `--enable-fuzzing`, run `make fuzz`. It
seeds the `frame`, `entry` and `recovery` corpora from `tests/unit/codec` and
`tests/unit/store`, then runs the `checked`, `validation`, `cluster_fuzz`,
`frame`, `entry` and `recovery` harnesses under `tests/fuzzy/` for `FUZZ_RUNS`
executions each (10000 by default); `FUZZ_RUNS` and `FUZZ_ARGS` can be set in
the environment or on the command line. See [test layers and
replay](../tests/README.md). In a build configured with `--enable-coverage`,
run `make coverage` for fresh profiles, a terminal report,
`coverage/html/index.html` and `coverage/coverage.lcov`. LLVM tools must match
the compiler's major. Coverage measures `src/` across every program run by
`make check`; test sources and system headers are excluded. Without the
matching configure option, `make fuzz` and `make coverage` fail and say which
option to use.

## Continuous integration

Three workflows start jobs on GitHub. `.github/workflows/ci.yml` runs one job
on every pull request. It installs the packages that `make check` needs,
runs `./bootstrap`, builds with Clang configured with
`--enable-werror` (so with ASan and UBSan), runs every test, and runs
`tools/docs check` and `actionlint`. For a pull request that changes only
Markdown files or files under `docs/`, it skips the build and tests but still
checks the design docs and workflows.

The job doesn't stop at the first failure, so one run reports all it can find:

- `make -k check-build` compiles every file and prints every file's errors.
- If that fails, a second build with `CC='clang -w'` builds what only warnings
  stopped. The job still fails.
- `make test-suite.log`, the part of `make check` that runs the tests, runs
  every test whose program was built and prints `test-suite.log` if one fails.
  An error in a library file leaves almost no test to run.
- `tools/docs check` and `actionlint` run whatever failed before them.

The other two workflows run nightly (`17 3 * * *` UTC), by hand, and on pull
requests according to these filters:

| Workflow in `.github/workflows/` | Pull request filter | Run plan | Artifact |
| --- | --- | --- | --- |
| `jepsen.yml` | ignores `**.md` and `docs/**` | three strict replicated runs without faults, 30 s each | `jepsen-store` |
| `jepsen-faults.yml` | selects `examples/**`, `tests/jepsen/**` and `.github/workflows/jepsen*.yml` | strict replicated runs: `partition`, `pause`, `partition,pause`, `kill`, `partition,pause,kill`, 60 s each | `jepsen-faults-store` |
| `jepsen-faults.yml` | same filter | strict durable runs: `kill`, `partition,pause,kill`, 60 s each | `jepsen-faults-durable-store` |

A library-only pull request runs the fault-free plan; a change only to
`tests/jepsen/README.md` runs both fault plans, and a change to a Jepsen workflow
runs all three plans. `main` has no rule requiring these checks; if a Jepsen
check becomes required, move its path-filter skip into the job, as in `ci.yml`,
so skipped pull requests don't wait for a check that never starts.

Both Jepsen workflows call `.github/workflows/jepsen-job.yml` with a run
list, time limit and artifact name. The two fault jobs run in parallel.
Each 20-minute job:

1. probes the namespace setup, exit statuses, connectivity and cleanup of
   `tests/jepsen/cluster`;
2. installs the build tools, Graphviz and nftables, and builds with ASan and
   UBSan;
3. runs `examples/kv-loopback`, for which a status of 77 is a failure too;
4. runs `lein test` and the CI runner's status and diagnostic fixtures;
5. runs the plan sequentially and reports each run's counts and fault evidence.

Both fault plans use the CLI defaults for workload and fault timings: a 10 s
kill cycle or mean partition or pause interval, 15 s settling, and 10 s
recovery. Settling and recovery follow
the timed phase and final cleanup (heal, resume and start, as enabled). Each
artifact holds `jepsen-store.tar.gz` if `store/` exists, even if a run fails.
Use the batch and trial in **Run Jepsen plan** to find
`store/ci.*/TRIAL/report.log` in the archive and the results, history and logs
under that trial's `store/latest/`. The report shows observed recovery by disk
treatment, with committed counts, and longest gaps without a client `:ok`
by role at the kill. The [Jepsen guide](../tests/jepsen/README.md#read-the-ci-fault-windows)
explains the evidence and what those measurements don't prove.

Each run-list entry is `FAULTS DURABILITY [OPEN-RECORD]`, with an explicit
`replicated` or `durable` mode. An unmarked run must pass. A fault run can be
marked with an existing `docs/design/open/` record: the summary names the
record whether the checker passes or refuses, and only a verified checker
refusal (status 1 or 2) is tolerated. Setup, startup and cluster errors still
fail the job.

Temper also runs `tools/docs check` at each delivery, through
`.temper/hooks/deliver`. The other checks above run by hand.
Generated Autotools files are ignored in Git but included in source
distributions, which start directly with `./configure`.
