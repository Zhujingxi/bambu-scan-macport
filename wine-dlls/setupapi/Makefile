CC_PE := x86_64-w64-mingw32-gcc

WIN_DIR := build/x86_64-windows
PE_DLL  := $(WIN_DIR)/setupapi.dll

.PHONY: all clean

all: $(PE_DLL)

$(WIN_DIR):
	mkdir -p $@

# The original Wine setupapi.dll must ship next to this as setupapw.dll (rename_original.py, run by build_dmg.sh).
$(PE_DLL): setupapi.c setupapi.def ../cudart64_12/patch_wine_builtin.py | $(WIN_DIR)
	$(CC_PE) -O2 -Wall -Wextra -Werror -std=c11 -shared setupapi.c setupapi.def -o $@
	python3 ../cudart64_12/patch_wine_builtin.py $@

clean:
	rm -rf build
