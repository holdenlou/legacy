# FILE host service (imports 65..74, message 14 still served)

A DAVM guest never sees a host file descriptor. The guest library
(`dasic/runtime/file.dasic`) calls the node's file service as host imports
65..74: one `FCALLR` per operation, executed in the guest's own thread, with the
bytes moved between the file and the guest's data window during the call. That is
the only path a program built from this tree uses; there is no request struct in
the guest, no request id, no `SEND`, no `IDLE` and no interrupt.

The ABI is the `DAVM_IMP_FILE_SVC_*` block in `davm/include/davm_imports.h`; the
implementation is `x86linux/file_service.c` (shared by the CPU node and the Intel
GPU node, which compiles the same runtime), the handlers are in `x86linux/cluster.c`
(next to the message dispatch), and the same file answers the older one-message
wire, `DAVM_MSG_ID_FILE = 14`, for guests built before the imports existed.

**One op word for everything.** The imports map one-to-one onto the message
kinds (0 OPEN .. 9 FLUSH); both entry points land in `file_service_request()`.

## Wire format

Every field is ONE 8-byte little-endian word, the same convention as the SEND
header and the MEM/VM services: a DASIC `STRUCT` of `INT` fields is this layout
byte for byte (on a 64-bit build every scalar member occupies one 8-byte cell),
so the guest writes the request through its struct and the host reads the same
bytes. A field narrower than a word (kind, mode) is still a word; only its low
bytes carry it. (The 16-bit tree packs the same fields into 32/24 bytes - a node
and its guests have to agree, which is why each tree has its own layout.)

### Request - 80-byte header, then the path bytes (not NUL terminated)

| off | field | meaning |
|----:|-------|---------|
| 0 | `kind` | 0 OPEN, 1 READ, 2 WRITE, 3 SEEK, 4 CLOSE, 5 STAT, 6 DELETE, 7 MKDIR, 8 RENAME, 9 FLUSH |
| 8 | `flags` | 0 |
| 16 | `status` | 0 in a request |
| 24 | `request_id` | guest-chosen, echoed by the answer |
| 32 | `handle` | READ/WRITE/SEEK/CLOSE/FLUSH; 0 otherwise |
| 40 | `offset` | READ/WRITE: **file** offset; SEEK: its signed argument |
| 48 | `length` | READ/WRITE: bytes wanted / provided |
| 56 | `vm_offset` | READ writes the data here, WRITE reads it here (in the VM's data window) |
| 64 | `mode` | OPEN: `DAVM_FILE_MODE_*`; SEEK: `DAVM_FILE_SEEK_*` |
| 72 | `path_len` | path bytes that follow |

### Answer - 56 bytes (7 words), never carries file data

| off | field | meaning |
|----:|-------|---------|
| 0 | `kind` | the request's kind |
| 8 | `flags` | 0 |
| 16 | `status` | `DAVM_FILE_OK` or a `DAVM_FILE_ERR_*` |
| 24 | `request_id` | the request's id |
| 32 | `handle` | OPEN: the new handle; otherwise the request's |
| 40 | `size` | OPEN/STAT: file size; SEEK: the new position; FLUSH: the length on disk |
| 48 | `count` | READ: actual_length; WRITE: written_length; STAT: file type |

A READ answers `actual_length` and puts the bytes in the guest's memory. That
is deliberate: the message cap (1024 B on both nodes) would otherwise cap the
file size an IO request can move, and a 16-bit VM must still be able to read a
5 GB file. The host loops over an internal chunk buffer (`DAVM_FILE_CHUNK`,
default 4096).

## Kinds

| kind | request fields | answer |
|-----:|----------------|--------|
| 0 OPEN | path, mode | status, handle, file_size |
| 1 READ | handle, offset, length, vm_offset | status, actual_length (0 = EOF) |
| 2 WRITE | handle, offset, length, vm_offset | status, written_length |
| 3 SEEK | handle, offset (signed), mode = origin | status, position |
| 4 CLOSE | handle | status |
| 5 STAT | path | status, file_size, file_type (0 file, 1 dir, 2 other) |
| 6 DELETE | path | status (a directory is refused with ISDIR) |
| 7 MKDIR | path | status (one level; the parent must exist) |
| 8 RENAME | `[len1 u16][from][len2 u16][to]` | status (the target must not exist) |
| 9 FLUSH | handle | status, length on disk |

OPEN modes: 0 READ (`rb`), 1 WRITE (`r+b`, existing, no truncate), 2 READ_WRITE
(`r+b`), 3 CREATE (`w+b`, creates or truncates), 4 APPEND (opens `r+b`, creates a
missing file, and every WRITE of that handle goes to the end regardless of its
offset - APPEND is emulated in the write path, not by O_APPEND, because a flush
rewrites the file from offset 0).

## No in-memory image: the FILE is the truth

Every READ and WRITE goes to the FILE, in chunks of the node's `chunk` size
(4096 by default) through a per-handle buffer. The whole-file image this service
used to keep is gone: it was a speed layer for the message path, a synchronous
call made it unnecessary, and it owned ~300 lines plus a node-wide byte budget.

What a guest can observe:

- **WRITE positions the FILE and writes; it does not buffer for later.** A
  reader that opens the same path sees the bytes once they are in the OS's hands
  - but the file service's contract is still FLUSH: a producer/consumer pair
  across VMs synchronises with FLUSH (or CLOSE).
- **FLUSH is the durability point**: `fflush`, cut the file to the length this
  handle wrote (`ftruncate`/`_chsize_s`), then `fsync`/`_commit`. The answer
  carries that length. CLOSE does the same, so a program that never flushes still
  leaves a correct file; FLUSH only decides *when*.
- **The cut is against the length at OPEN plus everything this handle wrote**, so
  a second VM's concurrent extension is not silently truncated away by a FLUSH
  that never wrote that far.
- A WRITE past the current end zero fills the gap, exactly like a file written at
  an offset - a hole reads back as zeros.
- Two handles on one path merge positionally (each WRITE takes the path's stripe
  lock), which is what two VMs writing different regions of one file expect.
- A crash between WRITEs and FLUSH can leave bytes the host had not fsynced; that
  is what the operation is for.

Cost: a WRITE is now a seek + write + `fflush` on the FILE instead of a memcpy.
A build that writes thousands of small records pays that; the lever is fewer,
larger WRITEs in the guest, not an image in the host.

## Status codes

| code | name | when |
|-----:|------|------|
| 0 | OK | |
| 1 | IO | a read/write/close failed |
| 2 | BAD_REQ | short message, unknown kind/mode, empty or odd path |
| 3 | NOENT | no such file or directory |
| 4 | ACCESS | outside the root, absolute path, `..`, drive letter, backslash, permission denied |
| 5 | HANDLE | unknown, foreign or already closed handle |
| 6 | EXISTS | MKDIR: the name is taken |
| 7 | NOTDIR | a path component is not a directory |
| 8 | ISDIR | the path is a directory (OPEN/DELETE) |
| 9 | NO_SPACE | the filesystem is full |
| 10 | TOO_LARGE | request over the service limit |
| 11 | RANGE | `vm_offset+length` past the data window, or a SEEK before 0 |

## Guarantees

- **A handle belongs to the VM that opened it.** The host binds the *sender*
  id (never an id from the payload); another VM presenting it gets HANDLE.
  Handles are `(generation << 16) | (slot + 1)`, so 0 is never valid and a
  closed handle cannot come back to life.
- **A VM's handles die with it**: stop, remove, restart and a successful
  migration all release them (`file_service_release_vm`, plus the halt path),
  and the host logs `[file] vm=N: closed K handle(s) on exit`.
- **No path leaves the root.** Absolute paths, `..`, drive letters, backslashes
  and control bytes are refused (ACCESS / BAD_REQ). The parent directory is
  canonicalised with `realpath` and must land inside the root, which is what
  stops a symlinked directory from escaping; an existing target is
  canonicalised too, which stops a final symlink.
- **READ/WRITE are positional.** Two VMs (or two handles) reading the same file
  never share a cursor, and a READ does not move its handle's cursor - only
  SEEK and APPEND do. `SEEK 0 from END` is how a program asks for the size.
- **Concurrency**: the handle table has one mutex, held only for a lookup or an
  insert, never across IO; each handle has its own mutex, so IO on different
  handles never serialises. WRITEs to the same file additionally take one of 64
  path-stripe locks: each WRITE request is atomic against other WRITEs of that
  file, and overlapping ranges are last-request-wins. READs are not serialised
  against WRITEs (a reader may see a half-written range while it is in flight).
- **64-bit everywhere on the host**: file size and offsets are `uint64_t`,
  `fseeko`/`_fseeki64` and `stat`/`_stati64` are used, so a file larger than
  2 GB works and one larger than 4 GB is a test case, not a limit.

## Configuration

| setting | argument | environment | default |
|---------|----------|-------------|---------|
| root | `--file-root DIR` / `cluster_set_file_root()` | `DAVM_FILE_ROOT` | the node's working directory |
| chunk | `file_service_init(root, chunk, ...)` | `DAVM_FILE_CHUNK` | 4096 (256 B .. 4 MiB) |
| handles | `file_service_init(..., max)` | `DAVM_FILE_HANDLES` | 256 (4 .. 65535) |

The node logs `[file] service ready: root=... chunk=... handles=...` at start,
and with `DAVM_FILE_LOG` one line per call:
`[file] vm=N kind=K req=R handle=H off=O len=L -> status=S (n=N size=SZ)`
(`req` is 0 on the import path - a call has no request id). That host-side line
is the evidence that the branch ran - a guest print only proves the answer
arrived.

## DASIC usage

```basic
INCLUDE "../runtime/file.dasic"

DIM H AS UINT32     ; handle
DIM N AS UINT       ; bytes of one call
DIM BUF[64] AS BYTE ; data

LET H = FILE-OPEN("notes.txt", FILE-MODE-CREATE)
LET N = FILE-WRITE(H, 0, 5, REF BUF)      ; data comes from BUF
PRINT "on disk=", FILE-FLUSH(H), "\n"    ; now, not at CLOSE
LET N = FILE-READ(H, 0, 64, REF BUF)      ; 0 = EOF
PRINT "size=", FILE-SEEK(H, 0, FILE-SEEK-END), "\n"
FILE-CLOSE(H)
```

| function | returns |
|----------|---------|
| `FILE-OPEN(PATH, MODE)` | handle (0 = failed, `FILE-STATUS` says why) |
| `FILE-READ(H, OFF, N, DST)` | bytes read into this VM's memory at `DST` (0 = EOF) |
| `FILE-WRITE(H, OFF, N, SRC)` | bytes written from `SRC` |
| `FILE-SEEK(H, OFF, ORIGIN)` | new position (64-bit); `0 - n` walks backwards |
| `FILE-FLUSH(H)` | status; `FILE-SIZE` is the length on disk afterwards |
| `FILE-CLOSE(H)` | status (flushes and cuts the file, like FLUSH) |
| `FILE-STAT(PATH)` | status; `FILE-SIZE` and `FILE-COUNT` (type) |
| `FILE-DELETE(PATH)` / `FILE-MKDIR(PATH)` | status |
| `FILE-RENAME(FROM, TO)` | status (the target must not exist) |

Every call sets `FILE-STATUS`, `FILE-HANDLE`, `FILE-SIZE` and `FILE-COUNT`, from
the one answer record the host writes (`STRUCT FILE-INFO`: status, handle, size,
count - one VM word each). A call is ONE import: `FILE-SVC-OPEN`,
`-READ`, `-WRITE`, `-SEEK`, `-CLOSE`, `-FLUSH`, `-STAT`, `-DELETE`, `-MKDIR`,
`-RENAME` (ABI 65..74). RENAME passes both names in one packed block,
`[len1 u16][from][len2 u16][to]`, because a call takes one path address.

DASIC cannot narrow a 32/64-bit value into a 16-bit expression, so
`FILE-READ`/`FILE-WRITE` return the count as a 16-bit `UINT` (one call can never
move more than the 32 KB data window); the 32-bit value is in `FILE-COUNT`.
Paths, modes, kinds and statuses are all `DEFINE`s - a program never spells a
number.

Example: `ide/examples/file_demo.dasic`.

## Tests

`x86linux/tests/test_file.py` drives a cluster node with a temporary root and
covers: create+write text, read back, binary round trip, SEEK from
BEGIN/CURRENT/END, EOF and short reads, missing file, invalid handle, double
CLOSE, two VMs writing one file at once, handles released when a VM exits,
illegal paths, a 300 KB file in 4096-byte blocks, FLUSH while the handle is still
open (the file on disk is checked from the host during a guest SLEEP), 10 MiB +
16 KiB written in 16 KiB blocks and cut to 10502144 bytes at FLUSH, and a 5 GiB
sparse file
(STAT, SEEK/READ/WRITE at 4 GiB + 8, a 4096-byte read across the 4 GiB boundary
and a read across 64 KiB).

```
python x86linux/tests/test_file.py --exe build/davm-cluster-server.exe \
    --dasic ../dasic/build/dasic.exe --dasm ../dasm/build/dasm.exe \
    --dlink ../dasm/build/dlink.exe \
    --runtime ../dasic/runtime/runtime.dasic \
    --file-dasic ../dasic/runtime/file.dasic
```

## What must never happen (three ways a guest used to freeze)

The message path (guests built before the imports) still waits for an answer
like this; the import path cannot lose a wakeup because it does not wait at all:

```dasic
SEND(REF REQ)
WAIT:
  IF DONE != 0 THEN GOTO OUT
  ASM
    IDLE
  ENDASM
  GOTO WAIT
```

1. **The answer is taken off the queue before `IDLE`.** The VM polls for messages
   after every instruction and runs the handler there, so the answer can be
   dequeued between the guest's `IF DONE` and its `IDLE`. `IDLE` then waited on
   an empty queue that would never fill again - a lost wakeup, seen under load
   (about one run in two on a 2 MB corpus, `pc` in the wait loop, `DONE` already
   1). Fixed in the host layer: `msg_dequeue()` sets a per-VM `wake_latch` and
   `davm_idle()` consumes it and returns instead of sleeping.
2. **A request with no answer.** `file_request()` used to `return` when
   `file_service_request()` returned 0, leaving the guest waiting for ever. It
   now always posts a 24-byte answer (BAD_REQ when the service had nothing).
3. **stdout blocking the service.** PRINT used to be written with
   `fwrite`/`fflush` on the host service thread - the same thread that serves
   every FILE request. A pipe whose reader stopped (a disconnected client,
   `| head`, a full pipe) blocked that thread for ever and took the file service
   with it. Output now goes through a bounded queue to a writer thread; if
   stdout stays blocked the overflow is dropped (`[out] N bytes dropped`), and
   shutdown leaves with `_Exit()` instead of waiting on the stdout lock. The VM
   status line on stderr drains that queue first, so a log that merges the two
   streams (`> log 2>&1`) never splits a guest line with `[VM n] ... exit`.

`DAVM_WATCH=1` prints the state of a VM that has been idle for more than 3 s
(pc, queue depth, FILE request/answer counters, flags) once a second, and
`DAVM_WATCH_ADDR=0x4b56` also dumps 12 bytes of that VM's data window - that is
how the lost wakeup above was identified from the guest's own `FILE-DONE`.

