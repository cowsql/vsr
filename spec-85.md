Minimal Ubuntu 26.04 CI, and fixes for what it found on ext4

Replace `.github/workflows/ci.yml` with a minimal recipe, and fix the failures that this new CI exposes. The GitHub runner's filesystem is ext4, which does true O_DIRECT. The development machine is on btrfs, which serves O_DIRECT through the page cache and so hides these failures.

## CI (`.github/workflows/ci.yml`)
- Runs on `pull_request` only, as the owner asked, so it runs once per offer and not twice. It does not trigger on push.
- One job on `ubuntu-26.04`, with no matrix:
  1. check out the code;
  2. `apt-get install autoconf automake make clang libclang-rt-dev`;
  3. `./bootstrap`, then in `build/` run `../configure --enable-werror` and `make -j$(nproc) check`;
  4. on failure, print `test-suite.log`.

## Store fix (`src/io/store.c`)
- A cold LOAD read every record it covered from the log file, including one still in the write ring whose write had not completed. With true O_DIRECT the read can pass the write and return zeros, so the store failed with `CORRUPT`. This showed in `uring_faults` `test_write_errors` after a crash and restart.
- `load_range` now ends a cold batch before a record whose write has not completed.
- `prepare_load` holds a load whose first record is unwritten until that write completes.
- Nothing changes in memory-only mode.

## Test fixes
- `tests/integration/executor_conformance.c`, `odirect_address`: this test assumed O_DIRECT accepts any buffer address, but ext4 rejects addresses below its DMA alignment. The test now offsets buffers by the alignment that `STATX_DIOALIGN` reports, through a new factory hook `direct_memory_alignment`. It skips when that alignment is unknown or a whole block.
- `tests/integration/uring_faults.c`, `test_write_errors`: the test now waits until the failing backup's store reports `-EIO` before it checks the fault's hit count. Before, it checked right after the group committed, while that write could still be in flight.

## Checks
- CI passes at the head.
- Locally, `make check` gives 74 PASS, 2 XFAIL (the known `dead_backup_apply` and `held_store_deadline`), 0 FAIL, and `make format-check` is clean.
- On a temporary ext4 disk, `test_write_errors` failed on 10 of 10 seeds before the store fix and passed on 12 of 12 after it.
