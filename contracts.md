# Contracts between the changes of "Every crashed node can start again"

Binding while the goal runs. The lasting design is in the repository:
`docs/design/io/store-open.md` and the decisions it cites.

## 1. Directory listing (`include/vsr-io.h`)

`VSR_IO_SQE_GETDENTS` is the last `enum vsr_io_sqe_opcode`, after
`VSR_IO_SQE_PROVIDE`. Semantics: `docs/design/io/uring.md`, "The executor
contract", row GETDENTS; why: `decisions/directory-listing`.

```c
VSR_IO_SQE_GETDENTS /* fd: dir; addr: path; addr2: buffer, aligned to 8;
                       length: its bytes; offset: 0, or the last entry's
                       position; result: bytes of vsr_io_dirent entries,
                       0 at the end */

/* One entry of a GETDENTS buffer, laid out as getdents64(2) writes it. The
 * next one starts `length` bytes after it. */
struct vsr_io_dirent {
    uint64_t inode;
    int64_t position; /* Where the entry after this one is read from. */
    uint16_t length;
    uint8_t type; /* DT_*, DT_UNKNOWN when the filesystem doesn't say. */
    char name[];  /* NUL-terminated. */
};
```
