PE_OUT_DIR := ../../build/wine-dlls/x86_64-windows
UNIX_OUT_DIR := ../../build/wine-dlls/x86_64-unix

MINGW_CC := x86_64-w64-mingw32-gcc
UNIX_CC := clang

PE_DLL := $(PE_OUT_DIR)/cudart64_12.dll
UNIX_SO := $(UNIX_OUT_DIR)/cudart64_12.so

all: $(PE_DLL) $(UNIX_SO)

$(PE_OUT_DIR):
	mkdir -p $(PE_OUT_DIR)

$(UNIX_OUT_DIR):
	mkdir -p $(UNIX_OUT_DIR)

$(PE_DLL): cudart64_12.c cudart64_12.def cudart_unixlib.h patch_wine_builtin.py | $(PE_OUT_DIR)
	$(MINGW_CC) -O2 -Wall -Wextra -shared -DWIN32_LEAN_AND_MEAN \
		cudart64_12.c cudart64_12.def -o $(PE_DLL) -lkernel32 -Wl,--enable-stdcall-fixup
	python3 patch_wine_builtin.py $(PE_DLL)

$(UNIX_SO): cudart64_12_unix.c cudart_unixlib.h ../../include/bambuscan_protocol.h ../../include/bambuscan_unix_ipc.h | $(UNIX_OUT_DIR)
	$(UNIX_CC) -arch x86_64 -O2 -Wall -Wextra -dynamiclib -I../../include \
		cudart64_12_unix.c -o $(UNIX_SO) -lpthread -Wl,-install_name,@rpath/cudart64_12.so

clean:
	rm -f $(PE_DLL) $(UNIX_SO)

.PHONY: all clean
