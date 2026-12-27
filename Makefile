UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)

ifeq ($(UNAME_S),Darwin)
  CC ?= clang
  SHLIB_EXT := dylib
  SHLIB_FLAGS := -dynamiclib -fPIC
  GC_LDFLAGS := -Wl,-dead_strip
  STRIP_CMD := strip -x
  ARCH_CFLAGS := -O3 -mcpu=native -flto
  PORTABLE_CFLAGS := -O3 -flto
  EXTRA_CFLAGS := -fvisibility=hidden
else
  CC ?= gcc
  SHLIB_EXT := so
  SHLIB_FLAGS := -shared -fPIC
  GC_LDFLAGS := -Wl,--gc-sections
  STRIP_CMD := strip -s
  ARCH_CFLAGS := -O3 -march=native -mtune=native -flto=auto -fno-plt -fno-semantic-interposition
  ifeq ($(UNAME_M),aarch64)
    PORTABLE_CFLAGS := -O3 -march=armv8-a -flto=auto -fno-plt
  else
    PORTABLE_CFLAGS := -O3 -march=x86-64-v2 -flto=auto -fno-plt
  endif
  EXTRA_CFLAGS := -fvisibility=hidden -ffunction-sections -fdata-sections -D_GNU_SOURCE
endif

CFLAGS := $(ARCH_CFLAGS) -fomit-frame-pointer $(EXTRA_CFLAGS) \
          -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-unused-result -std=gnu11 -pthread
LDFLAGS := $(ARCH_CFLAGS) $(GC_LDFLAGS) -pthread

SRCS := src/jit.c src/regex.c src/symbols.c src/index.c src/daemon.c src/cmds.c src/cmds_extra.c src/shell.c src/ffi.c
HDRS := src/blitz.h src/simd.h src/struct_idx.h src/roaring.h src/lz4_mini.h src/iouring_mini.h src/shm_bus.h src/blitz_abi.h src/vfs_watch.h src/fm_index.h src/nfa_simd.h src/git_native.h src/sqlite_native.h src/jit.h src/regex.h src/symbols.h src/index.h src/daemon.h src/cmds.h src/shell.h src/shell_ext.h

CMDS := q f v o k n u b z w g j t e

.PHONY: all clean install test bench pgo portable

portable: bin $(SRCS) src/main.c $(HDRS)
	$(CC) $(PORTABLE_CFLAGS) -fomit-frame-pointer $(EXTRA_CFLAGS) -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-unused-result -std=gnu11 -pthread $(SRCS) src/main.c -o bin/blitz-portable $(PORTABLE_CFLAGS) $(GC_LDFLAGS) -pthread
	$(STRIP_CMD) bin/blitz-portable

pgo:
	rm -rf /tmp/blitz-pgo bin && mkdir -p /tmp/blitz-pgo bin
	$(CC) $(CFLAGS) -fprofile-generate=/tmp/blitz-pgo $(SRCS) src/main.c -o bin/blitz $(LDFLAGS) -fprofile-generate=/tmp/blitz-pgo
	./bin/blitz q -c 'static\s+int\s+cmd_\w+' src >/dev/null || true
	./bin/blitz q -c '[0-9]{4}-[0-9]{2}' src >/dev/null || true
	./bin/blitz q -K src >/dev/null || true
	./bin/blitz f -d 2 src >/dev/null || true
	$(CC) $(CFLAGS) -fprofile-use=/tmp/blitz-pgo -fprofile-correction $(SRCS) src/main.c -o bin/blitz $(LDFLAGS) -fprofile-use=/tmp/blitz-pgo
	$(STRIP_CMD) bin/blitz
	rm -rf /tmp/blitz-pgo

all: bin/blitz bin/libblitz.$(SHLIB_EXT) bin/libblitz_core.a symlinks

bin/libblitz_core.a: bin $(SRCS) $(HDRS)
	@mkdir -p bin/obj
	@for s in $(SRCS); do $(CC) $(CFLAGS) -fPIC -c $$s -o bin/obj/$$(basename $$s .c).o; done
	ar rcs $@ bin/obj/*.o
	rm -rf bin/obj

bin:
	mkdir -p bin

bin/blitz: bin $(SRCS) src/main.c $(HDRS)
	$(CC) $(CFLAGS) $(SRCS) src/main.c -o $@ $(LDFLAGS)
	$(STRIP_CMD) $@

bin/libblitz.$(SHLIB_EXT): bin $(SRCS) src/builtin.c $(HDRS)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) $(SRCS) src/builtin.c -o $@ $(LDFLAGS)
	$(STRIP_CMD) $@

symlinks: bin/blitz
	@for c in $(CMDS); do ln -sf blitz bin/$$c; done
	@ln -sf blitz bin/blitz-sh

install: all
	mkdir -p $(HOME)/.local/bin $(HOME)/.local/lib/blitz
	cp -f bin/blitz $(HOME)/.local/bin/blitz
	cp -f bin/libblitz.$(SHLIB_EXT) $(HOME)/.local/lib/blitz/libblitz.$(SHLIB_EXT)
	@for c in $(CMDS); do ln -sf blitz $(HOME)/.local/bin/$$c; done
	@ln -sf blitz $(HOME)/.local/bin/blitz-sh
	@echo "enable -f $(HOME)/.local/lib/blitz/libblitz.$(SHLIB_EXT) $(CMDS)" > $(HOME)/.local/lib/blitz/env.sh
	@echo "Installed to $(HOME)/.local/bin and $(HOME)/.local/lib/blitz/libblitz.$(SHLIB_EXT)"
	@echo "For zero-fork builtins, set BASH_ENV=$(HOME)/.local/lib/blitz/env.sh or run:"
	@echo "  enable -f $(HOME)/.local/lib/blitz/libblitz.$(SHLIB_EXT) $(CMDS)"

clean:
	rm -rf bin
