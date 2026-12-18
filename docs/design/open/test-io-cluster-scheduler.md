# No client program of the seeded I/O scheduler sees an epoch change

Kind: gap
Affects: `tests/fuzzy/iocluster.c`, `tests/fuzzy/iocluster_clients.c`

`tests/fuzzy/iocluster` changes its group's membership under flag `32`
([iocluster-members.md](../iocluster-members.md)) and runs client programs on
`vsr-client.h` under flag `256` ([iocluster.md](../iocluster.md) "Clients"), but
refuses a profile with both. So a program sees one epoch: no `NEW_EPOCH` reaches
a lane or a read of the library there, and no test runs the library against real
engines through an epoch change.

What would close it: the two flags together, with a default profile that has
both in `make check`. The programs start with the known membership, follow
`NEW_EPOCH` by themselves, and I8 to I10 hold over more than one epoch.
