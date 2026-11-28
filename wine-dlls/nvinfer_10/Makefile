MINGW_CC ?= $(shell command -v x86_64-w64-mingw32-gcc 2>/dev/null || echo /opt/homebrew/bin/x86_64-w64-mingw32-gcc)
CFLAGS   := -O2 -Wall -Wextra -shared -static -static-libgcc

all: nvinfer_10.dll

nvinfer_10.dll: nvinfer_10.c nvinfer_10.def ../rc_super_resolution/stamp_wine_builtin.py
	$(MINGW_CC) $(CFLAGS) nvinfer_10.c nvinfer_10.def -lkernel32 -o nvinfer_10.dll -Wl,--enable-stdcall-fixup
	python3 ../rc_super_resolution/stamp_wine_builtin.py nvinfer_10.dll

clean:
	rm -f nvinfer_10.dll

.PHONY: all clean
