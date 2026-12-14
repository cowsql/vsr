# The store runs only on a file, not on a block device

Kind: gap
Affects: `src/io/store.c`, `src/io/snapshot.c`

The store keeps its log in a `log` file that it creates, allocates and
grows in a directory. Each checkpoint's client table is a `clients-<id>`
file in the same directory. Nothing lets the store use a raw block device
instead.

To close it: use the same layout at the device's fixed size, plus a
metadata area that holds the client tables in place of the
`clients-<id>` files.
