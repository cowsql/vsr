# Opening a stream scans every stream for its cookie

Kind: question
Affects: `src/io/stream.c`

For a caller stream, `vsr_io_streams_open` walks the whole stream table to
refuse a cookie that another caller requester stream already uses:
O(`limits.streams`) per STREAM_OPEN. Finding a free stream
(`stream_find_free`, at open and at a source's request frame) is another
such walk. That is cheap while streams are few, as the limits intend.

Still to choose: whether a larger stream table would justify an index of
the cookies.
