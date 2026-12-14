# The capture writer issues one READ per cold record

Kind: gap
Affects: `src/io/snapshot.c`

The capture writer copies each client's completed record into the new
clients file. A record still in the store's ring is copied hot. For each
other record, `writer_locate` sets up its own cold READ, and `writer_put`
invalidates the cold slab after one record. A large client table whose
records are mostly cold therefore costs one READ per record.

To close it: batch adjacent records of one segment, or of the base file,
into one READ, and keep the cold slab valid for every record it holds.
