CC_PE   := x86_64-w64-mingw32-gcc
CC_UNIX := clang

BUILD_DIR := build
WIN_DIR   := $(BUILD_DIR)/x86_64-windows
UNIX_DIR  := $(BUILD_DIR)/x86_64-unix

PE_SYS  := $(WIN_DIR)/wineusb.sys
UNIX_SO := $(UNIX_DIR)/wineusb.so

# ddk/ntddk.h includes <wdm.h> unqualified, so the ddk directory itself must be on the path
DDK_INC := $(shell $(CC_PE) -print-sysroot)/x86_64-w64-mingw32/include/ddk

CFLAGS_PE   := -O2 -Wall -Wextra -Werror -std=gnu11 -I$(DDK_INC) -fno-builtin -Wno-cast-function-type
CFLAGS_UNIX := -arch x86_64 -O2 -Wall -Wextra -Werror -std=c11 -fPIC -fvisibility=hidden

.PHONY: all clean

all: $(PE_SYS) $(UNIX_SO)

$(WIN_DIR) $(UNIX_DIR):
	mkdir -p $@

# Kernel driver: native subsystem, DriverEntry entry point, no CRT startup.
$(PE_SYS): wineusb.c unixlib.h bs_usb_ioctl.h ../cudart64_12/patch_wine_builtin.py | $(WIN_DIR)
	$(CC_PE) $(CFLAGS_PE) -shared -nostartfiles -Wl,--subsystem,native -Wl,-e,DriverEntry \
		wineusb.c -lntoskrnl -lntdll -lmsvcrt -o $@
	python3 ../cudart64_12/patch_wine_builtin.py $@

$(UNIX_SO): unixlib.c unixlib.h | $(UNIX_DIR)
	$(CC_UNIX) $(CFLAGS_UNIX) -dynamiclib -Wl,-install_name,wineusb.so \
		unixlib.c -framework IOKit -framework CoreFoundation -o $@

clean:
	rm -rf $(BUILD_DIR)
