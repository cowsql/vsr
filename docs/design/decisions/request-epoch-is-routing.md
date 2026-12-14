# A client request's body is not checked against its routing epoch

Governs: `src/validate.c`, `src/protocol.c`

`request_body()` validates request bodies for both client requests and
logged entries. For a logged entry it binds the body to the entry's epoch:
a RECONFIGURE membership must be numbered the entry's epoch plus one, and a
CHECK_EPOCH target must not exceed the entry's epoch; otherwise the entry
is `VSR_EINVAL`. For a client request it checks only the body's own shape:
a RECONFIGURE numbered for another epoch, or a CHECK_EPOCH target beyond
the routing epoch, is well formed, and the protocol answers it with an
ordinary reply.

Why:

- The code's own comment: "Routing preconditions on client requests
  produce protocol replies. A logged entry, however, must bind its control
  body to the entry's actual epoch."
- A request's epoch is only a routing precondition, which a retry may
  change after a redirect while identity, type and body stay the same
  (`include/vsr.h`, `struct vsr_request` and `struct vsr_check_epoch`;
  docs/vsr-api.md "Requests, replies, and reads"). Known duplicate results
  are resolved before a stale routing epoch is rejected, and a well-formed
  request that breaks a protocol rule gets an `INVALID` reply. The request
  routing in `src/protocol.c` does this in that order: duplicates first,
  then `NEW_EPOCH` for a routing epoch that is not current, `NOT_PRIMARY`
  off the normal primary, `INVALID` for a RECONFIGURE not numbered the
  current epoch plus one, `BUSY` while an epoch change is pending, and
  `INVALID` for a CHECK_EPOCH target beyond the routing epoch. Validation
  sees neither
  the duplicate table nor the current epoch, so it cannot make that call.
- A rejected event stays unconsumed and gets no reply, so a client whose
  request named the wrong epoch would get no answer.
- A logged entry has no routing epoch: the epoch it is logged in is the one
  its body acts on, so a mismatch there is malformed.

Rejected: binding a client request's body to its routing epoch in
validation. It would turn a protocol rejection into an API error, answer no
client, and reject retries that the duplicate table could still answer.
