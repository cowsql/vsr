# A primary about to stop cannot hand off its role

Kind: gap
Affects: `include/vsr.h`, `src/protocol.c`

A primary that is about to stop for a planned restart or shutdown has no
event that tells it to start a view change. The other members notice only
once the view timeout passes, so every planned stop of a primary costs a
view timeout without a primary.

The core follow-up agreed for the first application would close it: a
planned primary handoff event in `include/vsr.h`, so the primary starts the
view change itself before it stops.
