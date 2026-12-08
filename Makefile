# make predefines CC=cc, so a plain "CC ?= gcc" NEVER takes effect: `?=` only assigns
# an undefined variable, and in a shell without a `cc` symlink the build then dies with
# "cc: No such file or directory". Override only the BUILT-IN default; an explicit CC
# from the environment or the command line (make CC=...) still wins.
ifeq ($(origin CC),default)
CC := gcc
endif
# The VM core lives in the sibling repo and is compiled IN PLACE - this tree keeps
# no vm.c/davm.h/davm_bin.h copies or symlinks: git-for-Windows materialises a
# symlink as a text file (the compiler then reads the target path as C), and a
# stale copy silently shadows the core.
DAVM_CORE ?= ../../davm
CORE_INC  := $(DAVM_CORE)/include
CORE_VM   := $(DAVM_CORE)/src/vm.c
# Every object that reads a DAVM field depends on these headers, not only on the
# .c/.cpp it was compiled from: DAVM's field offsets are the ABI between the C
# and C++ objects linked here, and a stale object reads vm->db at the PREVIOUS
# offset - which silently turns every guest data address into a wild one (the
# symptom is a SIGSEGV in the first handler that dereferences the data window,
# long after the header changed). Listing the headers on the objects is what
# makes a header-only layout change rebuild them.
CORE_HDR  := $(wildcard $(CORE_INC)/*.h)

# The program image (code/rodata/interrupt) is shared per bin and addressed in
# the guest's 0x8000..0xFFFF window; only the data image lives in vm->mem.
# The message payload is a byte array; 32 B is too small for a UDP datagram, so
# the x86 host carries 256 B (248 B of UDP data + the 8-byte UDP header). The
# limit is per node: the GPU node and the AVR build keep their own values, and
# the migration wire stays a fixed 32 bytes (MIG_MSG_BYTES) regardless.
CFLAGS   ?= -std=c11 -Wall -Wextra -O2 -g -DDAVM_MSG_MAX_BYTES=1024 -I. -I$(CORE_INC)
# VM word width: 64 (build/) or 32 (build32/). The node, the guests and the
# compiler must agree, so this is the same switch as the other subdirectories.
VM_SIZE  ?= 64
CFLAGS   += -DVM_SIZE=$(VM_SIZE)
ifeq ($(VM_SIZE),64)
BUILD    := build
else ifeq ($(VM_SIZE),32)
BUILD    := build32
else ifeq ($(VM_SIZE),16)
BUILD    := build16
else
$(error VM_SIZE must be 64, 32 or 16)
endif

CXX      ?= g++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -O2 -g -I. -I$(CORE_INC)
# Every -D that shapes a struct layout must be passed to BOTH compilers: the C++
# side (ui_service.cpp) reads VMCtx fields that the C side writes, and a
# different DAVM_MSG_MAX_BYTES silently shifts every offset after the message
# buffer (it cost a day: the debugger's pause flag read as 0 from C++).
CXXFLAGS += -DVM_SIZE=$(VM_SIZE) -DDAVM_MSG_MAX_BYTES=1024
ifdef WINDIR
# GetDpiForWindow / Per-Monitor v2 are declared once the SDK sees this.
CXXFLAGS += -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00
endif

# Directories. The shell (gfx/host) is toolkit-free and is linked against the
# one backend left: gfx/backend-win32 (one HWND, no toolkit). The Qt host that
# used to be the Linux one is retired - it lives on as a snapshot in the
# qtbackend-legacy repository, and nothing here builds it.
GFX_DIR   := ../../gfx
SHELL_DIR := $(GFX_DIR)/host
WIN_DIR   := $(GFX_DIR)/backend-win32
TEXT_DIR  := $(GFX_DIR)/text

FT_CFLAGS := $(shell pkg-config --cflags freetype2)
FT_LIBS   := $(shell pkg-config --libs freetype2)
# A static link needs FreeType's own static dependencies (bzip2, png, zlib,
# harfbuzz, brotli...), which the plain --libs list leaves to the dynamic
# loader. pkg-config knows the whole set for --static.
FT_LIBS_STATIC := $(shell pkg-config --static --libs freetype2)
ifeq ($(strip $(FT_LIBS)),)
$(error FreeType not found: install the freetype2 development package)
endif

# The text stack is toolkit-free (FreeType glyphs into a raw BGRA target), and
# it is the one the Win32 backend renders every glyph through.
TEXT_SRC  := $(TEXT_DIR)/font_service.cpp $(TEXT_DIR)/glyph_atlas.cpp \
             $(TEXT_DIR)/text_renderer.cpp $(TEXT_DIR)/text_service.cpp \
             $(TEXT_DIR)/text_utf8.cpp
TEXT_OBJS := $(BUILD)/font_service.o $(BUILD)/glyph_atlas.o $(BUILD)/text_renderer.o \
             $(BUILD)/text_service.o $(BUILD)/text_utf8.o

SHELL_OBJS := $(BUILD)/ui_shell_common.o $(BUILD)/ui_service.o

# The UI host: gfx/backend-win32, one HWND and no toolkit - also the only one
# that can link -static into a single self-contained exe. The Qt host that used
# to be the Linux one is retired (qtbackend-legacy), so naming it is an error
# with a pointer rather than a second build path that no longer exists.
UI_BACKEND ?= win32
ifneq ($(strip $(UI_BACKEND)),win32)
$(error UI_BACKEND=$(strip $(UI_BACKEND)) is not built any more: the Qt host became the qtbackend-legacy repository, and gfx/backend-win32 is the only host)
endif
ifndef WINDIR
$(error the UI host is gfx/backend-win32: this node builds on Windows only)
endif
UI_OBJS  := $(SHELL_OBJS) $(TEXT_OBJS) \
            $(BUILD)/win_shell.o $(BUILD)/win_host.o $(BUILD)/win_image.o \
            $(BUILD)/gfx_win32.o $(BUILD)/gfx_bind.o $(BUILD)/gfx_layer.o
DISPLAY_OBJ := $(BUILD)/Display_win.o
# gdi32: the DIB blit; user32: the window; ole32: CoInitialize for the file
# dialog; comdlg32: GetOpenFileName.
WIN_LIBS    := -lgdi32 -luser32 -lole32 -lcomdlg32 -luuid

# STATIC=1: one self-contained executable (the reason the Win32 host exists).
STATIC ?= 0
ifeq ($(STATIC),1)
LDFLAGS += -static -static-libgcc -static-libstdc++
FT_LIBS := $(FT_LIBS_STATIC)
endif

# Windows (MinGW) needs ws2_32 for Winsock; on Linux sockets live in libc.
ifdef WINDIR
LIBSOCK  := -lws2_32
else
LIBSOCK  :=
endif

.PHONY: all test-cluster clean davm32 davm16

# Two hosts share every source: `davm` runs one image with the whole foreign
# interface set and no control plane, `davm-cluster-server` adds the TCP
# protocol. Keeping both on the same objects is what makes the two agree.
all: $(BUILD)/davm $(BUILD)/davm-cluster-server

$(BUILD)/Display_win.o: Display_win.cpp Display.h $(CORE_HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c -o $@ Display_win.cpp

# ---- the toolkit-free shell ------------------------------------------------
$(BUILD)/ui_shell_common.o: $(SHELL_DIR)/ui_shell_common.cpp $(SHELL_DIR)/ui_shell.h $(GFX_DIR)/gfx_bind.h $(GFX_DIR)/include/gfx.h $(CORE_HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(SHELL_DIR) -I$(GFX_DIR) -I$(GFX_DIR)/include -c -o $@ $(SHELL_DIR)/ui_shell_common.cpp

# ui_service.cpp names no toolkit: the same object links into both hosts.
$(BUILD)/ui_service.o: ui_service.cpp ui_service.h $(SHELL_DIR)/ui_shell.h $(GFX_DIR)/gfx_bind.h $(GFX_DIR)/include/gfx.h $(CORE_HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(SHELL_DIR) -I$(GFX_DIR) -I$(GFX_DIR)/include -c -o $@ ui_service.cpp

# ---- the Win32 host --------------------------------------------------------
$(BUILD)/win_shell.o: $(WIN_DIR)/win_shell.cpp $(SHELL_DIR)/ui_shell.h $(WIN_DIR)/win_host.h $(WIN_DIR)/gfx_win32.h $(WIN_DIR)/win_image.h $(CORE_HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(SHELL_DIR) -I$(WIN_DIR) -I$(GFX_DIR) -I$(GFX_DIR)/include $(FT_CFLAGS) -c -o $@ $(WIN_DIR)/win_shell.cpp

$(BUILD)/win_host.o: $(WIN_DIR)/win_host.cpp $(WIN_DIR)/win_host.h $(WIN_DIR)/gfx_win32.h $(WIN_DIR)/win_image.h $(CORE_HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(WIN_DIR) -I$(GFX_DIR) -I$(GFX_DIR)/include $(FT_CFLAGS) -c -o $@ $(WIN_DIR)/win_host.cpp

$(BUILD)/win_image.o: $(WIN_DIR)/win_image.cpp $(WIN_DIR)/win_image.h | $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(WIN_DIR) -c -o $@ $(WIN_DIR)/win_image.cpp

# The backend renders text through the shared stack in gfx/text, whose headers
# it spells "text/<name>.h", so gfx/ is the include root.
$(BUILD)/gfx_win32.o: $(WIN_DIR)/gfx_win32.cpp $(WIN_DIR)/gfx_win32.h $(WIN_DIR)/win_image.h $(GFX_DIR)/include/gfx.h $(CORE_HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(WIN_DIR) -I$(GFX_DIR) -I$(GFX_DIR)/include $(FT_CFLAGS) -c -o $@ $(WIN_DIR)/gfx_win32.cpp

# ---- the graphics runtime (both hosts) -------------------------------------
$(BUILD)/gfx_bind.o: $(GFX_DIR)/gfx_bind.c $(GFX_DIR)/gfx_bind.h $(GFX_DIR)/include/gfx.h $(GFX_DIR)/include/gfx_layer.h $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -I$(GFX_DIR) -I$(GFX_DIR)/include -c -o $@ $(GFX_DIR)/gfx_bind.c

$(BUILD)/gfx_layer.o: $(GFX_DIR)/gfx_layer.c $(GFX_DIR)/include/gfx_layer.h $(GFX_DIR)/include/gfx.h $(CORE_HDR) | $(BUILD)
	$(CC) $(CFLAGS) -I$(GFX_DIR) -I$(GFX_DIR)/include -c -o $@ $(GFX_DIR)/gfx_layer.c

# ---- the text stack (FreeType + a raw BGRA target) -------------------------
# These sources spell their headers "text/<name>.h", so the include root is
# gfx/, not the text/ directory itself. -I$(TEXT_DIR) alone compiles only when
# the objects already exist - a clean build (a fresh clone, another machine)
# stopped at the first one.
$(BUILD)/font_service.o: $(TEXT_DIR)/font_service.cpp $(TEXT_DIR)/font_service.h | $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(GFX_DIR) -I$(TEXT_DIR) $(FT_CFLAGS) -c -o $@ $(TEXT_DIR)/font_service.cpp

$(BUILD)/glyph_atlas.o: $(TEXT_DIR)/glyph_atlas.cpp $(TEXT_DIR)/glyph_atlas.h | $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(GFX_DIR) -I$(TEXT_DIR) $(FT_CFLAGS) -c -o $@ $(TEXT_DIR)/glyph_atlas.cpp

$(BUILD)/text_service.o: $(TEXT_DIR)/text_service.cpp $(TEXT_DIR)/text_service.h | $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(GFX_DIR) -I$(TEXT_DIR) $(FT_CFLAGS) -c -o $@ $(TEXT_DIR)/text_service.cpp

$(BUILD)/text_renderer.o: $(TEXT_DIR)/text_renderer.cpp $(TEXT_DIR)/text_renderer.h | $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(GFX_DIR) -I$(TEXT_DIR) $(FT_CFLAGS) -c -o $@ $(TEXT_DIR)/text_renderer.cpp

$(BUILD)/text_utf8.o: $(TEXT_DIR)/text_utf8.cpp $(TEXT_DIR)/text_utf8.h | $(BUILD)
	$(CXX) $(CXXFLAGS) -I$(GFX_DIR) -I$(TEXT_DIR) $(FT_CFLAGS) -c -o $@ $(TEXT_DIR)/text_utf8.cpp

# Cluster node (no GUI): the same runtime with the control-protocol CLI.
# The network block: the portable host service and its ONE platform port,
# compiled in place from ../../network/backend (the same way vm.c and the gfx
# runtime are). A node with a different socket API replaces net_port_posix.c
# with its own port and nothing else changes.
NET_DIR  := ../../network/backend
NET_SRC  := $(NET_DIR)/net_host.c $(NET_DIR)/net_port_posix.c
NET_HDR  := $(NET_DIR)/net_host.h $(NET_DIR)/net_port.h

# The plain host: the same runtime, one image, no control plane. main.c parses
# only the run's own options (--steps / --headless / --file-root) and hands the
# rest of the words to the guest as its command line.
HOST_SRC := main.c platform.c debug.c migration_stub.c far.c file_service.c thread_svc.c cluster.c

# STATIC changes which libraries the link takes, and make only compares times.
# The choice is a stamp whose NAME carries it: a switch looks for a different
# file, does not find it, creates it, and the link follows; a re-run of the same
# choice finds the stamp in place and does nothing. It is NOT a FORCE'd
# prerequisite any more: some makes treat a prerequisite whose recipe ran as
# changed even when its timestamp did not, and relinked on every run.
UI_STAMP := $(BUILD)/.ui-backend-$(UI_BACKEND)-$(STATIC)

$(UI_STAMP): | $(BUILD)
	@rm -f $(BUILD)/.ui-backend $(BUILD)/.ui-backend-*
	@touch $@

$(BUILD)/davm: $(UI_STAMP) $(HOST_SRC) main.c cluster.h platform.h file_service.h thread_svc.c $(NET_SRC) $(NET_HDR) $(CORE_VM) $(wildcard $(CORE_INC)/*.h) socket_compat.h $(DISPLAY_OBJ) $(UI_OBJS) | $(BUILD)
	$(CC) $(CFLAGS) -I$(NET_DIR) -I. $(LDFLAGS) -o $@ $(HOST_SRC) $(NET_SRC) $(CORE_VM) $(DISPLAY_OBJ) $(UI_OBJS) -lpthread -lstdc++ $(FT_LIBS) $(WIN_LIBS) $(LIBSOCK)

$(BUILD)/davm-cluster-server: $(UI_STAMP) cluster_main.c cluster.c cluster.h platform.c debug.c debug.h migration.c migration.h far.c far.h file_service.c file_service.h thread_svc.c $(NET_SRC) $(NET_HDR) $(CORE_VM) $(wildcard $(CORE_INC)/*.h) socket_compat.h $(DISPLAY_OBJ) $(UI_OBJS) | $(BUILD)
	$(CC) $(CFLAGS) -I$(NET_DIR) -I. $(LDFLAGS) -o $@ cluster_main.c cluster.c platform.c debug.c migration_stub.c far.c file_service.c thread_svc.c $(NET_SRC) $(CORE_VM) $(DISPLAY_OBJ) $(UI_OBJS) -lpthread -lstdc++ $(FT_LIBS) $(WIN_LIBS) $(LIBSOCK)

$(BUILD):
	mkdir -p $(BUILD)

test-cluster: $(BUILD)/davm-cluster-server
	@bash tests/test_cluster.sh

clean:
	echo "cleaning $(BUILD) $(BUILD32) $(BUILD16) $(BUILD_TEST)"
	rm -rf build build32 build16 build_test

# The 32-bit (4-byte-word) node, same sources.
davm32:
	$(MAKE) VM_SIZE=32 all

# The 16-bit (2-byte-word) node, same sources.
davm16:
	$(MAKE) VM_SIZE=16 all
