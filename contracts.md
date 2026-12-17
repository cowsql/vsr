# Shapes the goal's changes share

Binding while the goal runs. The design is `store-retry.md`.

## Recovered row (`include/vsr.h`)

`struct vsr_recovered` gains as its last member `uint64_t clients_through`: the op
of the newest completed client record the store holds, its checkpoint's client
table included; 0 for none or unknown, which is always allowed.

## Room (`include/vsr.h`)

Two events, both with status 0, `data` NULL and lease 0:

```c
VSR_EVENT_ROOM,       /* id: entries the store still takes. */
VSR_EVENT_CLIENT_ROOM /* id: new clients the store still takes. */
```

They are added at the end of `enum vsr_event_type`, so no value changes.

- Each number counts **beyond every STORE the core has emitted** when the event is
  given to it. The host counts the STOREs it still holds; the core subtracts what
  it has accepted and not yet emitted. So a number never depends on a sequence or
  a log position, and a TRUNCATE needs no special case.
- Between two events the core counts down itself: an emitted APPEND of n entries
  takes n, and an emitted entry that this replica proposed as primary for a new
  client takes one client. A backup or a transfer can't tell which clients are
  new, so the host reports VSR_EVENT_CLIENT_ROOM again after every STORE that adds
  a client or replaces the client table.
- An APPEND that stores held entries again takes none: the host counted a copy for
  each entry already (`store-retry.md` 4.1 and 5.1).
- A later event replaces an earlier one. 0 is a valid number.
- Entries the core accepted on an earlier number are still stored when a smaller
  one comes: holding them would stall a view change. They keep their place,
  because a number falls by more than the entries emitted only through records
  that the reserve pays for (`store-retry.md` 4.1).
- A host that never sends one sets no limit, for that number alone.
- They are accepted in every state, also while stopping, where they do nothing.

The host sends both before the other events of a step whenever the numbers may
have changed, and again after every STORE it accepted, an equal number included:
the core has taken that STORE off its own. VSR_EVENT_CLIENT_ROOM isn't sent while
a STORE with entries is held, because the store hasn't looked at its clients yet;
the core has counted those it proposed.

Core side, for the changes that build on it:

```c
/* src/protocol.h */
bool vsr_protocol_entry_room(const struct vsr *v, uint32_t count);
bool vsr_protocol_short(const struct vsr *v);
```

- `vsr_protocol_entry_room`: whether `count` more entries may be accepted now.
- `vsr_protocol_short`: a room was reported and not one entry may be accepted.

## APPEND (`include/vsr.h`, `docs/vsr-api.md` "Indexed storage")

`first` is the log's end, as before, or every entry of the change is one that the
log holds already, the same in all fields. Such entries are stored again: the log
and the clients' index don't change (`store-retry.md` 5.1). One APPEND never does
both. No change type, event or stored form is added.

## Client limit

`VSR_REPLY_LIMIT` is emitted by the core, final for that incarnation as
`vsr-client.h` says. `VSR_ELIMIT` from `vsr_step` keeps its meaning for an
oversized request.

A deposed primary can give LIMIT to a request that a later primary executed
(`docs/design/open/limit-from-deposed-primary.md`). The refusal at submit had the
same weakness. This goal doesn't fix it.

## Snapshot sync

`VSR_OP_SNAPSHOT_SYNC` may complete `VSR_IO_RETRY`: not on media, and it will not
be; the core takes the snapshot again.

The DROP of such an image names the safe store revision in `task.sequence`, as
every DROP does, and the core's contract with a host doesn't change. The
library alone knows that no revision needed it, and doesn't wait for the media
(`store-retry.md` section 8).

## Store status (`include/vsr-io.h`)

`struct vsr_io_store_status` gains `uint64_t room`: the entries last reported to
the core, `UINT64_MAX` for a fenced store. `waiting` and `error`:
`store-retry.md` 2.7.
