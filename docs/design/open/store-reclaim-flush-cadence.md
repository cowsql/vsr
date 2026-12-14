# A RECLAIM far ahead of the SYNCs makes the store flush for slots

Kind: gap
Affects: `src/io/store.c`

A RECLAIM takes effect only as far as the sequence on media; the rest
applies as flushes advance it (decisions/freeing-floor, `reclaim_apply`). In
FDATASYNC mode, a core that reclaims far ahead of its SYNCs therefore frees
little. When the store runs out of slots with a floor term waiting for the
media, it requests a flush of its own (`flush_request`, in the seal path).
This is correct, but it flushes at the pace of slot exhaustion, which is not
the cheapest cadence.

To close it: flush ahead when a pending RECLAIM would free slots and free
slots run low, or batch RECLAIMs with the SYNCs that follow them.
