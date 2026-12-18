# A link stays closing when its teardown never runs

Kind: gap
Affects: `src/io/link.c`

An installed link's teardown is a `SHUTDOWN`, a `CANCEL` of its receive if
one is armed, and a `CLOSE` of its slot (io/link.md "Closing and
shutdown"). Their results are not looked at: a CLOSING link becomes FREE
once every slot it owns has completed (link invariant 11), and the armed
multishot `RECV` completes only when the `SHUTDOWN` or the `CANCEL` reaches
it. Closing the slot does not end it: the request holds its own reference
to the socket.

If the kernel refuses both the `SHUTDOWN` and the `CANCEL` before they run,
whatever the errno, the receive stays armed and the link stays CLOSING for
good, holding its link entry and its file slot. With every link so, the
engine runs out of both: dials find no entry, listeners arm no `ACCEPT`.
`tests/integration/kernel_refusals.c` met it with the hook refusing every
link record before it ran (`IOW_FAIL_CHAINED`), `ENOMEM` then `ENOBUFS`:
after the second span no link entry was free on any node and the group
never answered again. With either the `SHUTDOWN` or the `CANCEL` run, every
errno of the shortage and environment lists passes, so the sweep fails its
teardown records only once they ran (`IOW_FAIL`).

Whether a kernel ever refuses both with a shortage or an environment errno
is not known; the hook makes it so. To close it: when a teardown record of
a link whose receive is still armed fails, emit the `SHUTDOWN` and the
`CANCEL` again after the engine's backoff (decisions/errno-classes), as a
failed slot clear is.
