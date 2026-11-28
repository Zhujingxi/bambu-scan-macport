CC_PE := x86_64-w64-mingw32-gcc

WIN_DIR := build/x86_64-windows
PE_DLL  := $(WIN_DIR)/winusb.dll

.PHONY: all clean

all: $(PE_DLL)

$(WIN_DIR):
	mkdir -p $@

$(PE_DLL): winusb.c winusb.def ../wineusb/bs_usb_ioctl.h ../cudart64_12/patch_wine_builtin.py | $(WIN_DIR)
	$(CC_PE) -O2 -Wall -Wextra -Werror -std=c11 -shared winusb.c winusb.def -o $@
	python3 ../cudart64_12/patch_wine_builtin.py $@

clean:
	rm -rf build
