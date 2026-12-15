# A replica attached in place of a smaller one can find its slabs in the ring

Kind: gap
Affects: `src/io/replica.c`, `src/io/pool.c`

Once every replica entry is attached, the slabs beyond the shares go to the
ring (decisions/lease-slabs). A detach grows the leases' share again, but
the kernel returns a provided slab only once it has filled it. If the next
replica has more `input_leases` than the one it replaces, `vsr_io_attach`
accepts it by the slab rule while part of its share may still be in the
ring. Until receives bring those slabs back, its LOAD results take FREE
slabs from the reserve. On an engine that receives nothing, they can use it
up, and the next LOAD waits.

To close it: keep the surplus out of the ring at all times, or register the
buffer ring again when a replica is detached.
