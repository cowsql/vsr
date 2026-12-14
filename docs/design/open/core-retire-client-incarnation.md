# A client incarnation can never be retired

Kind: gap
Affects: `include/vsr.h`, `src/protocol.c`, `src/io/store.c`

The contract keeps every client incarnation's latest completed record
forever, through checkpoints and reconfiguration, and provides no deletion
(`struct vsr_client_record` in `include/vsr.h`). The client table and every
checkpoint therefore grow with the number of incarnations ever seen.
`max_clients` bounds that growth only by refusing new incarnations with
`LIMIT`.

The core follow-up agreed for the first application would bound it
further: a logged request that retires an incarnation on a clean client
disconnect, so the store can drop its record.
