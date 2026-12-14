# A primary about to stop cannot hand off its role

Kind: gap
Affects: `include/vsr.h`, `src/protocol.c`

A primary that is about to stop for a planned restart or shutdown has no
event that tells it to start a view change: the event types in
`include/vsr.h` are TIME, MESSAGE, REQUEST, CLIENT_QUERY, READ,
CHECKPOINT, COMPLETE and STOP. STOP only quiesces the instance; it sends
nothing to the group, and after it no new operation is issued. The other
members notice only once the view timeout passes, so every planned stop of
a primary costs a view timeout without a primary.

A planned primary handoff event in `include/vsr.h` would close it: the
primary would start the view change itself before it stops.
