# An EXTERNAL completion without a node records a library code as an errno

Kind: bug
Affects: `src/io/link.c`

`vsr_io_links_handshake_done` closes the link when the caller completes a
`HANDSHAKE` op with status OK but gives no node: `done` is NULL or its node
is `VSR_IO_NO_NODE`. It passes `VSR_EINVAL` to `link_close` as the reason.
`VSR_EINVAL` is -1, a library code, not an errno.

`link_close` stores the reason in the link's `error` and, for an outbound
link, in the node's `last_error`. `vsr_io_node_status` then reports
`last_error` -1, which `include/vsr-io.h` documents as a negative errno, so
it reads as `-EPERM`. The node's backoff counts the failure as usual.

To close it: close such a link with an errno, `-EACCES` like a refused
completion or `-EINVAL`, and test the status a caller sees.
