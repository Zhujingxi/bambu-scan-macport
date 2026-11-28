CC_PE := x86_64-w64-mingw32-gcc

WIN_DIR := build/x86_64-windows
PE_DLL  := $(WIN_DIR)/vcomp140.dll

.PHONY: all clean

all: $(PE_DLL)

$(WIN_DIR):
	mkdir -p $@

$(PE_DLL): vcomp140.c vcomp140.def ../cudart64_12/patch_wine_builtin.py | $(WIN_DIR)
	$(CC_PE) -O2 -Wall -Wextra -Werror -std=gnu11 -shared -static-libgcc vcomp140.c vcomp140.def -o $@
	python3 ../cudart64_12/patch_wine_builtin.py $@

clean:
	rm -rf build
