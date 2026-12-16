# No campaign runs a large command or a manifest larger than its command

Kind: gap
Affects: `tests/fuzzy/scenario.c`

The validation matrix (`docs/design/testing.md`) includes campaigns with
large commands and small manifests, and with small commands and large
manifests. The scheduler has two fixed size configurations,

- by default, from `mem_options` in `tests/lib/memory_cluster.c`,
  1024-byte commands and results and 64-byte manifests;
- with flag `2`, 32-byte commands, 18-byte results and 8-byte manifests.

The default configuration's limits are those of large commands with small
manifests, and it runs, but every command the scheduler submits is 32
bytes, so no large command runs. Neither configuration has a manifest limit
above its command limit, so checkpoint transfer with a manifest larger than
the commands around it runs in no campaign.

Commands sized from `command_bytes`, and a scheduler flag, or a choice
under an existing one, that sets `manifest_bytes` above `command_bytes`,
then campaigns with them, run when a person asks for them
(`docs/design/testing.md` "Campaigns"), would close it.
