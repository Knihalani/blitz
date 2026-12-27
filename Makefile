CC := gcc
CFLAGS := -O3 -march=native -mtune=native -flto=auto -fno-plt -fomit-frame-pointer \
          -fvisibility=hidden -fno-semantic-interposition -ffunction-sections -fdata-sections \
          -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-unused-result -std=gnu11 \
          -D_GNU_SOURCE -pthread
LDFLAGS := -O3 -march=native -flto=auto -Wl,--gc-sections -pthread

SRCS := src/jit.c src/regex.c src/symbols.c src/index.c src/daemon.c src/cmds.c src/cmds_extra.c src/ffi.c
HDRS := src/blitz.h src/simd.h src/struct_idx.h src/roaring.h src/lz4_mini.h src/iouring_mini.h src/shm_bus.h src/blitz_abi.h src/vfs_watch.h src/fm_index.h src/nfa_simd.h src/git_native.h src/sqlite_native.h src/jit.h src/regex.h src/symbols.h src/index.h src/daemon.h src/cmds.h

CMDS := q f v o k n u b z w g j t e

.PHONY: all clean install test bench pgo portable

portable: bin $(SRCS) src/main.c $(HDRS)
	$(CC) -O3 -march=x86-64-v2 -flto=auto -fno-plt -fomit-frame-pointer -fvisibility=hidden -ffunction-sections -fdata-sections -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-unused-result -std=gnu11 -D_GNU_SOURCE -pthread $(SRCS) src/main.c -o bin/blitz-portable -O3 -march=x86-64-v2 -flto=auto -Wl,--gc-sections -pthread
	strip -s bin/blitz-portable

pgo:
	rm -rf /tmp/blitz-pgo bin && mkdir -p /tmp/blitz-pgo bin
	$(CC) $(CFLAGS) -fprofile-generate=/tmp/blitz-pgo $(SRCS) src/main.c -o bin/blitz $(LDFLAGS) -fprofile-generate=/tmp/blitz-pgo
	./bin/blitz q -c 'static\s+int\s+cmd_\w+' src >/dev/null || true
	./bin/blitz q -c '[0-9]{4}-[0-9]{2}' src >/dev/null || true
	./bin/blitz q -K src >/dev/null || true
	./bin/blitz f -d 2 src >/dev/null || true
	$(CC) $(CFLAGS) -fprofile-use=/tmp/blitz-pgo -fprofile-correction $(SRCS) src/main.c -o bin/blitz $(LDFLAGS) -fprofile-use=/tmp/blitz-pgo
	strip -s bin/blitz
	rm -rf /tmp/blitz-pgo

all: bin/blitz bin/libblitz.so bin/libblitz_core.a symlinks

bin/libblitz_core.a: bin $(SRCS) $(HDRS)
	@mkdir -p bin/obj
	@for s in $(SRCS); do $(CC) $(CFLAGS) -fPIC -c $$s -o bin/obj/$$(basename $$s .c).o; done
	ar rcs $@ bin/obj/*.o
	rm -rf bin/obj

bin:
	mkdir -p bin

bin/blitz: bin $(SRCS) src/main.c $(HDRS)
	$(CC) $(CFLAGS) $(SRCS) src/main.c -o $@ $(LDFLAGS)
	strip -s $@

bin/libblitz.so: bin $(SRCS) src/builtin.c $(HDRS)
	$(CC) $(CFLAGS) -shared -fPIC $(SRCS) src/builtin.c -o $@ $(LDFLAGS)
	strip -s $@

symlinks: bin/blitz
	@for c in $(CMDS); do ln -sf blitz bin/$$c; done

install: all
	mkdir -p $(HOME)/.local/bin $(HOME)/.local/lib/blitz
	cp -f bin/blitz $(HOME)/.local/bin/blitz
	cp -f bin/libblitz.so $(HOME)/.local/lib/blitz/libblitz.so
	@for c in $(CMDS); do ln -sf blitz $(HOME)/.local/bin/$$c; done
	@echo "enable -f $(HOME)/.local/lib/blitz/libblitz.so $(CMDS)" > $(HOME)/.local/lib/blitz/env.sh
	@echo "Installed to $(HOME)/.local/bin and $(HOME)/.local/lib/blitz/libblitz.so"
	@echo "For zero-fork builtins, set BASH_ENV=$(HOME)/.local/lib/blitz/env.sh or run:"
	@echo "  enable -f $(HOME)/.local/lib/blitz/libblitz.so $(CMDS)"

clean:
	rm -rf bin
