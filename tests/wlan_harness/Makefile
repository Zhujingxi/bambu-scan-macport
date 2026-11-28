CC_NATIVE := clang
CC_PE     := x86_64-w64-mingw32-gcc

ROOT_DIR  := ../..
INC_DIR   := $(ROOT_DIR)/include
WLAN_RT   := $(ROOT_DIR)/native/wlan-runtime
WLAN_DLL  := $(ROOT_DIR)/wine-dlls/wlanapi

BUILD_DIR := build
DAEMON    := $(BUILD_DIR)/wlan_daemon
NATIVE_T  := $(BUILD_DIR)/test_native_wlan
WIN_TEST  := $(BUILD_DIR)/wlan_test.exe

.PHONY: all clean

all: $(DAEMON) $(NATIVE_T) $(WIN_TEST)

$(BUILD_DIR):
	mkdir -p $@

$(WLAN_RT)/libbs_wlan.a:
	$(MAKE) -C $(WLAN_RT)

$(DAEMON): wlan_daemon.m $(WLAN_RT)/libbs_wlan.a | $(BUILD_DIR)
	$(CC_NATIVE) -arch arm64 -fobjc-arc -Wall -Wextra -Werror -O2 \
		-I$(INC_DIR) -I$(WLAN_RT) \
		wlan_daemon.m $(WLAN_RT)/libbs_wlan.a \
		-framework CoreWLAN -framework CoreLocation -framework Foundation \
		-o $@

$(NATIVE_T): test_native_wlan.c $(WLAN_RT)/libbs_wlan.a | $(BUILD_DIR)
	$(CC_NATIVE) -arch arm64 -Wall -Wextra -Werror -O2 \
		-I$(INC_DIR) -I$(WLAN_RT) \
		test_native_wlan.c $(WLAN_RT)/libbs_wlan.a \
		-framework CoreWLAN -framework CoreLocation -framework Foundation \
		-o $@

$(WIN_TEST): wlan_test.c | $(BUILD_DIR)
	$(MAKE) -C $(WLAN_DLL)
	$(CC_PE) -O2 -Wall -Wextra -Werror -std=c11 \
		wlan_test.c $(WLAN_DLL)/build/libwlanapi.a \
		-liphlpapi -lws2_32 \
		-o $@

clean:
	rm -rf $(BUILD_DIR) wlan_daemon
