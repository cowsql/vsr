# The KEYED handshake and the per-frame MAC are not built

Kind: gap
Affects: `src/io/link.c`, `src/io/codec.c`, `src/io/engine.c`, `include/vsr-io.h`

`VSR_IO_HANDSHAKE_KEYED` is reserved in `include/vsr-io.h`, and
`vsr_io_init` refuses it with `EINVAL`. Only TRUSTED and EXTERNAL links
exist. A TRUSTED link's integrity is CRC32C alone. The HELLO carries a
nonce, but nothing compares it.

Nothing has been built for the design's built-in shared-secret
challenge-response over a keyed hash, or for its optional per-frame MAC
under a per-connection key. The nonces come from the engine's generator,
which gives unique values, not secret ones (decisions/engine-entropy). A
keyed handshake needs secret nonces from an entropy pool that the loop
refills.

To close it: build the challenge-response in the link's handshake, the
optional MAC on the frames, and a secret nonce source. Then accept KEYED
in `vsr_io_init`.
