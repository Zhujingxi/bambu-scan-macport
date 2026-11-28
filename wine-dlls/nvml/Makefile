MINGW_CC ?= $(shell command -v x86_64-w64-mingw32-gcc 2>/dev/null || echo /opt/homebrew/bin/x86_64-w64-mingw32-gcc)
CFLAGS   := -O2 -Wall -Wextra -Werror -shared -static -static-libgcc

all: nvml.dll

nvml.dll: nvml.c nvml.def ../rc_super_resolution/stamp_wine_builtin.py
	$(MINGW_CC) $(CFLAGS) nvml.c nvml.def -lkernel32 -o nvml.dll -Wl,--enable-stdcall-fixup
	python3 ../rc_super_resolution/stamp_wine_builtin.py nvml.dll

clean:
	rm -f nvml.dll

.PHONY: all clean
