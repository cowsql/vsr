# A CLIENTS record with an equal number is checked by its op only

Kind: gap
Affects: `src/io/store.c`

Index application (`apply_clients`) treats a CLIENTS record whose request
number equals the entry's current number as the same result. It reports
`CORRUPT` only when the ops differ. It does not compare the result bytes,
because the entry's current record may be cold, so reading it would take
a disk read. Two records with the same number and op but different
results pass unnoticed. A base file's record merged into the table
(`vsr_io_store_base_record`) is checked the same way: an equal number
with another op is refused, an equal op is taken as the same record.

To close it: compare a digest of the result, kept in the entry or carried
in the record, when the numbers are equal.
