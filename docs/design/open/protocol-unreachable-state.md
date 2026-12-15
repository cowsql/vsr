# The protocol module keeps branches no caller reaches and fields nothing reads

Kind: question
Affects: `src/protocol.c`, `src/protocol.h`

Several parts of the protocol module have no effect on the code as it is:

- **The loaded-boot install branch.** `boot_complete` installs the
  application and replays (`BOOT_INSTALL` with `replay` set) when
  `vsr_extension_boot_loaded` returns false. That function returns what
  `vsr_transition_boot_loaded` returns, and every path of
  `vsr_transition_boot_loaded` returns true, so a loaded store always leaves
  the boot machine in RECOVER for the transition module.
- **The INSTALL completion's replay case.** The `VSR_TAG_INSTALL` completion
  sets `BOOT_READY` without entering NORMAL when `replay` is set and
  `stable_commit != 0`. Only the boot machine issues that tag. Apart from the
  branch above, it reaches INSTALL only from a NEW store's PERSIST step,
  where nothing appears to set `replay`.
- **The CHECKPOINT event case.** `vsr_protocol_event` sets
  `checkpoint_requested` on `VSR_EVENT_CHECKPOINT`, but
  `vsr_extension_event` hands every CHECKPOINT event to the checkpoint
  module and reports it handled, so the case never runs. The checkpoint
  module sets the flag itself.
- **Fields written and never read.** `load_first` and `load_end` are set
  when a log load is issued and read nowhere. `clients_sequence` is set by
  `advance_transactions` and by the checkpoint module and read nowhere.
  `retry_at` in `struct vsr_protocol` is set once by `vsr_protocol_init`
  and read nowhere: each peer keeps its own `retry_at`. `checkpoint` and
  `reads` in `struct vsr_protocol` are never set or read: the extension
  modules' state hangs off `extension` (`struct vsr_extension`).

None of this is known to be wrong. A reader can mistake these branches for
live paths, and a change to the boot hand-off could revive them without
tests: no test reaches them.

What would close it: either delete the unreachable branches and the unused
fields, or, where a branch is meant to be live (a loaded boot that the
transition module declines), make it reachable and cover it with a test.
