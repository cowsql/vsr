# Executor addresses are raw socket addresses, Unix sockets included

Governs: `src/io/link.c`, `include/vsr-io.h`
Formerly: io-design 25

Node and listen addresses are raw socket addresses as the kernel takes
them: `AF_INET`, `AF_INET6` or `AF_UNIX`, pathname or abstract, rather than
a library structure. The executor's connect and bind records carry what the
real io_uring records carry.

Two link rules follow from `AF_UNIX`: Linux has no zero-copy send on it, so
a link that meets the refusal sends plainly from then on
(decisions/send-flag-rule), and a dialed `AF_UNIX` peer gets no
`TCP_NODELAY` record (decisions/tcp-nodelay).

Why: the executor is a virtual io_uring and mirrors its records, so it takes
the addresses io_uring takes. The first application listens on abstract Unix
sockets.

Rejected: a library address structure limited to INET, which cannot name
the first application's sockets and needs translating at every record.
