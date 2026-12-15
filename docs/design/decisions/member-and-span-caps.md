# Members per configuration and spans per blob are compile-time caps

Governs: `include/vsr.h`, `src/validate.c`, `src/io/codec.c`, `src/client/client.c`

A membership holds at most `VSR_MAX_MEMBERS` (16) members and a blob at most
`VSR_MAX_SPANS` (8) spans, whatever its kind. Both are macros of
[include/vsr.h](../../../include/vsr.h), like `VSR_MAX_STORE_CHANGES`, and
`struct vsr_limits` has no field for either count. Every check of a count
reads the cap: the core's validation, the host's decoders and the client. A
count above its cap is refused before any member or span is read.

`vsr_client_options.members` is no second bound on a membership. It is the
capacity a client reserves for the one it keeps, and it can't exceed the cap.

Why: the two counts are the fan-out of every descriptor. With a constant
fan-out, a descriptor has a fixed size and its arrays can be inline, so a
region is a count times a record's size and no module derives a worst case
by hand (`decisions/fixed-descriptor-records`). The counts must also agree
across a deployment, and a constant of the header does so without a setting
that two replicas could set apart. Sixteen members allow `f = 7`. A blob's
size is limited in bytes, so the span cap limits only how many buffers an
adapter scatters it over.

The price is memory: each descriptor takes its largest size, so a group of
three pays for sixteen members in every entry record.

Rejected: runtime limits, which make every record's size a formula over the
options. Also rejected: a runtime limit below the cap, which would save no
memory once the arrays are inline, and would give one count two bounds.
