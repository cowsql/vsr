# Changing vsr's code

Read this before you change or review code, tests or the build.
[AGENTS.md](AGENTS.md) holds the rules for all work.

## Before you edit

Run `tools/docs which PATH` on each file you will change. Read the
invariants of the area doc it names and the sections that cover your change,
and any decision or open problem whose name bears on it. The doc's `Tests:`
line names the tests that prove the area: those are the ones to run.

## Set up a build

Once for each checkout, from the repository root:

```sh
./bootstrap
mkdir -p build/asan
cd build/asan
../../configure --enable-werror
```

This is the build CI uses: Clang, with ASan and UBSan. Run every `make` and
test command below from `build/asan`. After a change to `Makefile.am` or
`configure.ac`, `make` regenerates what it needs.

## The loop: edit, build, test

Build and run only the tests that cover what you changed. For
`src/io/store.c`:

```sh
nice -n 19 make -j2 tests/unit/store && nice -n 19 ./tests/unit/store
```

The machine is often someone's workstation, shared with other agents. So run
at most two jobs at a time, at low priority: builds, tests and any script
that loops over them.

1. Write or change the test first, and see it fail for the reason you
   expect. A test added for code that already works must fail when you
   break the rule it pins; then restore the code.
2. Change the code until that test passes.
3. Before you move on, run the rest of the area's tests: the programs on the
   `Tests:` line, and those of any other area whose behavior you changed.

- Name the programs as `make` targets, as above. `make check TESTS=...`
  builds every test program first, so it is slow in the loop.
- `tests/unit/store`, `tests/unit/engine` and the `tests/integration/`
  programs over `tests/lib/io_world` run one test when `VSR_STORE_TEST`,
  `VSR_ENGINE_TEST` or `IOW_TEST` names it. A name that matches nothing runs
  nothing and passes, so check the output.
- After a change to the core's protocol, also run `tests/fuzzy/cluster`, the
  seeded fault simulation, without arguments: that is the run `make check`
  has. A failure prints the seed that replays it.
- After a change to a public header, also build
  `tests/integration/libheader.a`.
- Exit status 77 is a skip, not a pass: the machine couldn't run the test.
- The other programs of `tests/fuzzy/` on a `Tests:` line, such as
  `recovery`, are libFuzzer harnesses. This build doesn't have them; skip
  them.

## Before you finish

1. Run `make format`.
2. Run `tools/docs check` from the repository root, after you fix every
   sentence your change made false. Search the documents and comments for
   the names and behavior you changed, the ones written for people included.
3. Run the tests that cover your change once more.
4. Optionally, run `nice -n 19 make -j2 check` once, at the end of the
   session. It runs every test layer and the examples. CI runs the same
   programs on each pull request that changes code.

Don't run anything that costs more unless a person asks for it; a document,
a plan or a review doesn't count. That covers `make fuzz`, seeded campaigns,
`benchmark`, `coverage`, `check-valgrind`, `analyze`, `compile-commands`,
`lint` and `distcheck`. When a person asks,
[docs/development.md](docs/development.md) says how.

A campaign is more than 100 seeds in all for one change, beyond those of
`make check`, however they are started: a shell loop over seeds counts. To
reproduce a bug, stop at the first seed that shows it, then write the
scripted test. Don't hunt for unrelated bugs; one that a test meets gets its
record in `docs/design/open/`.

Temper's `.temper/hooks/deliver` runs `tools/docs check` at each delivery.
It builds and tests nothing, so the tests you ran are the local proof. Say
in your report which ones they were.

If what you built departs from the design, or you found a false sentence you
didn't fix, report it, naming the document and section. In temper, put it in
`finish`'s `raised` lines where your run has them. [DESIGN.md](DESIGN.md)
says how to record a departure.

## Code

- Include the generated `config.h` before any system header in a `.c` file.
- Do size arithmetic with the helpers in `src/checked.h`, and check their
  result.
- The core (`src/*.c`) calls nothing but the `mem*` functions: no
  allocation, I/O, clock or randomness.

## Tests

- A test checks the code against an independent history and its own
  accounting of ownership and durability, not against a second spelling of
  the implementation's decisions.
- Use `CHECK` from `tests/lib/check.h`, never `assert`. Don't include a
  library `.c` file in a test.
- A test's purpose and origin go in its own header comment.
- Register a new program in `Makefile.am`: add it to its layer's list and
  give it `_SOURCES` and `_LDADD`. [tests/README.md](tests/README.md) gives
  the layers and the seeded scheduler's arguments.
- A test that reproduces an open bug goes in `XFAIL_TESTS`, with one record
  in `docs/design/open/`. The change that fixes the bug keeps the test, takes
  it out of `XFAIL_TESTS` and deletes the record.
