# legacy - archived DAVM host backends

This repository is an ARCHIVE. Nothing here is maintained and nothing here is
built by the active tree.

## What is here

`davm-imp/x86linux` as it stood in `holdenlou/davm64` at commit `6506eea`
(2026-12-08), copied verbatim with its path prefix stripped:

- `main.c`, `platform.c`, `file_service.c`, `thread_svc.c`, `far.c`,
  `migration.c`, `debug.c` - the single-process host and its services
- `cluster.c`, `cluster_main.c` - `davm-cluster-server`, the UDP multi-VM node
- `ui_service.cpp`, `Display_win.cpp` - the window host (Win32 and the retired
  Qt one)
- `test_*.sh`, `tests/`, `bench.sh` - the node's own suites
- `FILE-SERVICE.md` - the FILE service wire format

## Why it is archived

The active host is `davm-imp/x64` in `holdenlou/davm64`: it speaks the direct
FILE / IO / thread / UI calls and is the only host the DASIC runtime targets.
The x86linux node kept the old message-based (SEND/FAR) dialect, ran the
retired Qt window backend, and carried a second copy of the cluster, debug and
migration machinery that the GPU node and the game extension compiled in.
Keeping two host dialects meant every runtime change had to be made twice, so
the tree was split: the active host stays in `davm64`, this one is history.

## Building it (if you really need to)

This directory was `davm64/davm-imp/x86linux`, and its Makefile compiles the VM
core and the window shell IN PLACE from the parent tree:

    DAVM_CORE ?= ../../davm          # include/ + src/vm.c
    GFX_DIR   := ../../gfx           # the toolkit-free window shell
    NET_DIR   := ../../network/backend

So a build needs the matching `davm64` checkout and this tree placed back at
`davm64/davm-imp/x86linux`:

    git clone git@github.com:holdenlou/davm64.git
    git -C davm64 checkout 6506eea
    rm -rf davm64/davm-imp/x86linux
    cp -r legacy davm64/davm-imp/x86linux
    make -C davm64/davm-imp/x86linux VM_SIZE=64      # or 32 / 16

The `davm/src/vm.c` and `davm/include/` of that commit are the core this host
was written against; the current core has moved on and is not guaranteed to
link. No fixes will be made here.
