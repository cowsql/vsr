# No public atomic-publish helper

Kind: gap
Affects: `include/vsr-io.h`, `src/io/snapshot.c`

The engine publishes a file atomically when a fetch installs a clients file:
write a temporary file, fsync it, rename it, fsync the directory
(`src/io/snapshot.c`). An application that wants the same for its own files
must build the sequence again from executor records, because the helper is
not public. It stays private until a need appears
(decisions/helpers-deferred).

A public helper in `include/vsr-io.h` that runs the sequence over the
engine's executor would close this, once an application asks for one.
