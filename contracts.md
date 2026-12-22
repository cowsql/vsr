# Interfaces for durable kv

## Server and Jepsen mode

`kv serve [--durable] ...` and `kv recover [--durable] ...` take the flag first, before the node. Omission explicitly selects replicated. `kv client` does not take this flag. A store durability refusal exits 1 and identifies the incompatible durability mode in the diagnostic; other identity failures keep their meaning.

The Jepsen test map's `:durability` is `:replicated` (the default, also the interpretation of a missing key in old fixtures) or `:durable`. CLI spelling `--durability replicated|durable`. All launchers use one mode; the test record retains it.
