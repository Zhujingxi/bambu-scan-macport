CC_PE := x86_64-w64-mingw32-gcc

# Same libusb release (1.0.30, nano 12037) that scan_device.dll / sss_io.dll link statically.
LIBUSB_VER    := 1.0.30
LIBUSB_SHA256 := 2ae28adb0bb9558c86135c4e1c11b320b0805461e207a64a6e520a114094bf07
LIBUSB_TGZ    := build/libusb-$(LIBUSB_VER).tar.gz
LIBUSB_DIR    := build/libusb-$(LIBUSB_VER)/libusb

LIBUSB_SRC := core.c descriptor.c hotplug.c io.c strerror.c sync.c \
	os/events_windows.c os/threads_windows.c os/windows_common.c os/windows_usbdk.c os/windows_winusb.c

.PHONY: all clean

all: build/usb_probe.exe

$(LIBUSB_DIR)/core.c:
	mkdir -p build
	curl -sSfL -o $(LIBUSB_TGZ) https://github.com/libusb/libusb/archive/refs/tags/v$(LIBUSB_VER).tar.gz
	echo "$(LIBUSB_SHA256)  $(LIBUSB_TGZ)" | shasum -a 256 -c -
	tar xzf $(LIBUSB_TGZ) -C build

build/usb_probe.exe: usb_probe.c config.h $(LIBUSB_DIR)/core.c
	$(CC_PE) -O2 -Wall -I. -I$(LIBUSB_DIR) -I$(LIBUSB_DIR)/os -include config.h \
		usb_probe.c $(addprefix $(LIBUSB_DIR)/,$(LIBUSB_SRC)) -o $@

clean:
	rm -rf build
