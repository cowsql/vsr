# Comments in wire.h and codec.h disagree with the code

Kind: bug
Affects: `src/io/wire.h`, `src/io/codec.h`

These comments state things the code does not do:

- `src/io/wire.h`, above `struct vsr_io_wire_hello`, says the nonce comes
  from the executor's entropy and that in TRUSTED mode it is echoed. In
  fact the link fills its own nonce from the engine's generator
  (`vsr_io_engine_random`, decisions/engine-entropy), and each side sends
  its own. No side echoes or compares a nonce.
- `src/io/wire.h`, in the "Frames" block, says the decoder rejects a frame
  on either CRC. In fact `vsr_io_codec_get_frame` checks only the header
  CRC, and the caller checks the body CRC with `vsr_io_cursor_crc`. That is
  what `src/io/codec.h` says. The block also leaves out two checks the
  decoder makes: a zero reserved field and a length that is a multiple of 8.
- `src/io/codec.h`, in `struct vsr_io_encoder`, says `stage` holds the
  private position "object, entry, span, offset". Only `offset` is used
  (open/codec-encoder-rewalk).

To close it: correct the three comments to match the code, as
docs/design/io/codec.md describes it.
