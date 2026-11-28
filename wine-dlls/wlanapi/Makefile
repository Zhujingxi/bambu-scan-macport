CC_PE   := x86_64-w64-mingw32-gcc
CC_UNIX := clang

ROOT_DIR := ../..
INC_DIR  := $(ROOT_DIR)/include
WLAN_RT  := $(ROOT_DIR)/native/wlan-runtime

BUILD_DIR   := build
WIN_DIR     := $(BUILD_DIR)/x86_64-windows
UNIX_DIR    := $(BUILD_DIR)/x86_64-unix

PE_DLL      := $(WIN_DIR)/wlanapi.dll
PE_IMPLIB   := $(BUILD_DIR)/libwlanapi.a
UNIX_SO     := $(UNIX_DIR)/wlanapi.so

CFLAGS_PE   := -O2 -Wall -Wextra -Werror -std=c11 -I$(INC_DIR) -I$(WLAN_RT)
CFLAGS_UNIX := -arch x86_64 -O2 -Wall -Wextra -Werror -std=c11 -fPIC -fvisibility=hidden -I$(INC_DIR) -I$(WLAN_RT)

.PHONY: all clean

all: $(PE_DLL) $(UNIX_SO)

$(WIN_DIR) $(UNIX_DIR):
	mkdir -p $@

$(PE_DLL): wlanapi.c wlanapi.def unixlib.h $(INC_DIR)/bambuscan_protocol.h $(WLAN_RT)/bs_wlan_wire.h | $(WIN_DIR)
	$(CC_PE) $(CFLAGS_PE) -shared wlanapi.c wlanapi.def \
		-Wl,--out-implib,$(PE_IMPLIB) \
		-liphlpapi -lws2_32 \
		-o $@
	python3 -c 'import pathlib, struct; p = pathlib.Path("$@"); b = bytearray(p.read_bytes()); pe = struct.unpack_from("<I", b, 0x3c)[0]; assert pe >= 0x60, f"pe_off={pe:#x}"; b[0x40:0x60] = b"Wine builtin DLL".ljust(32, b"\x00"); p.write_bytes(b)'

$(UNIX_SO): unixlib.c unixlib.h $(INC_DIR)/bambuscan_protocol.h $(INC_DIR)/bambuscan_unix_ipc.h $(WLAN_RT)/bs_wlan_wire.h | $(UNIX_DIR)
	$(CC_UNIX) $(CFLAGS_UNIX) -dynamiclib -Wl,-install_name,wlanapi.so \
		unixlib.c -o $@

clean:
	rm -rf $(BUILD_DIR)
