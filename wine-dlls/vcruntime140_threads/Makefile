MINGW_CC ?= $(shell command -v x86_64-w64-mingw32-gcc 2>/dev/null || echo /opt/homebrew/bin/x86_64-w64-mingw32-gcc)
CFLAGS   := -O2 -Wall -Wextra -shared -static -static-libgcc

all: vcruntime140_threads.dll

vcruntime140_threads.dll: vcruntime140_threads.c vcruntime140_threads.def ../rc_super_resolution/stamp_wine_builtin.py
	$(MINGW_CC) $(CFLAGS) vcruntime140_threads.c vcruntime140_threads.def -lkernel32 -o vcruntime140_threads.dll -Wl,--enable-stdcall-fixup
	python3 ../rc_super_resolution/stamp_wine_builtin.py vcruntime140_threads.dll

clean:
	rm -f vcruntime140_threads.dll

.PHONY: all clean
