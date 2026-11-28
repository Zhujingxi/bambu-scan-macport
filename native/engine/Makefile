ROOT := ../..

CXX := clang++
CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -Werror -fobjc-arc -arch arm64 \
	-I$(ROOT)/include -I$(ROOT)/native/metal-runtime -I$(ROOT)/native/sr-runtime -I$(ROOT)/native/wlan-runtime

METAL_LIB := $(ROOT)/build/metal-runtime/libbs_metal.a
RUST_LIB  := $(ROOT)/target/release/libptx2msl.a
SR_LIB    := $(ROOT)/native/sr-runtime/libbs_sr.a
WLAN_LIB  := $(ROOT)/native/wlan-runtime/libbs_wlan.a

FRAMEWORKS := \
	-framework Metal \
	-framework MetalPerformanceShaders \
	-framework CoreWLAN \
	-framework CoreLocation \
	-framework Foundation \
	-framework Accelerate \
	-framework IOKit

TARGET := bambuscan-engine

all: $(TARGET)

$(TARGET): main.mm $(METAL_LIB) $(RUST_LIB) $(SR_LIB) $(WLAN_LIB) \
           $(ROOT)/include/bambuscan_protocol.h $(ROOT)/include/bambuscan_unix_ipc.h \
           $(ROOT)/native/metal-runtime/bs_metal_server.h \
           $(ROOT)/native/sr-runtime/bs_sr.h \
           $(ROOT)/native/wlan-runtime/bs_wlan.h
	$(CXX) $(CXXFLAGS) main.mm $(METAL_LIB) $(RUST_LIB) $(SR_LIB) $(WLAN_LIB) $(FRAMEWORKS) -o $@

clean:
	rm -f $(TARGET)

.PHONY: all clean
