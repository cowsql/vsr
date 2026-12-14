# Codec

Covers: `src/io/codec.c`, `src/io/codec.h`, `src/io/wire.h`, `src/io/cursor.c`, `src/io/cursor.h`, `src/io/crc32c.c`, `src/io/crc32c.h`
Contract: `include/vsr-io.h`
Tests: `tests/unit/codec.c`, `tests/unit/cursor.c`, `tests/unit/crc32c.c`, `tests/fuzzy/frame.c`, `tests/fuzzy/entry.c`

Status: not yet migrated. The codec's design is still in
`docs/io-design.md` section 5 "Network", "Wire format", and in
`docs/io-implementation.md` section 3 "Modules", "Cursor", "CRC32C" and
"Codec", and section 4 "Wire format".
