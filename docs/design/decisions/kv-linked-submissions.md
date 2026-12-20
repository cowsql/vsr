# kv stops if a short submission cuts a linked chain

Governs: `examples/kv-ring.c`, `examples/kv-server.c`

When an enter consumes only a prefix of the SQ, kv leaves the remaining
entries in their mapped slots. It retries them before preparing more work,
except when the last consumed entry links to the first unconsumed entry.
In that case the driver returns `-EIO`. The server reports the error and
exits without freeing storage whose I/O may still be live.

Why: Linux ends the chain at the submission boundary. A second enter
cannot make an operation depend on one submitted by the first enter.

Rejected: submitting the suffix alone loses the dependency; replaying the
whole chain repeats operations already submitted.
