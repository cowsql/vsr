# No campaign uses a manifest larger than its command

Kind: gap
Affects: `tests/fuzzy/scenario.c`

The validation matrix (`docs/design/testing.md`) includes campaigns with
large commands and small manifests, and with small commands and large
manifests. Only the first runs: the scheduler has two fixed size
configurations,

- by default, from `mem_options` in `tests/lib/memory_cluster.c`,
  1024-byte commands and results and 64-byte manifests;
- with flag `2`, 32-byte commands, 18-byte results and 8-byte manifests.

Both have a manifest smaller than a command, so checkpoint transfer with a
manifest larger than the commands around it runs in no campaign.

A scheduler flag, or a choice under an existing one, that sets
`manifest_bytes` above `command_bytes`, then campaigns with it as in
`docs/design/testing.md` "Campaigns", would close it.
