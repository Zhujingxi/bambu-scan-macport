ROOT := ../..
RUST_LIB := $(ROOT)/target/release/libptx2msl.a
BUILD_DIR := $(ROOT)/build/metal-runtime

CXX := clang++
CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -fobjc-arc -arch arm64
FRAMEWORKS := -framework Metal -framework Foundation -framework IOKit

all: $(BUILD_DIR)/libbs_metal.a $(BUILD_DIR)/bambuscan-ptx-compile $(BUILD_DIR)/bambuscan-engine-metal

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/bs_metal_runtime.o: bs_metal_runtime.mm bs_metal_server.h $(ROOT)/include/bambuscan_protocol.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c bs_metal_runtime.mm -o $@

$(BUILD_DIR)/libbs_metal.a: $(BUILD_DIR)/bs_metal_runtime.o
	ar rcs $@ $<

$(BUILD_DIR)/bambuscan-ptx-compile: bambuscan_ptx_compile.mm $(ROOT)/include/bambuscan_unix_ipc.h $(BUILD_DIR)/libbs_metal.a $(RUST_LIB) | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) bambuscan_ptx_compile.mm $(BUILD_DIR)/libbs_metal.a $(RUST_LIB) $(FRAMEWORKS) -o $@

$(BUILD_DIR)/bambuscan-engine-metal: bambuscan_engine_metal.mm $(BUILD_DIR)/libbs_metal.a $(RUST_LIB) | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) bambuscan_engine_metal.mm $(BUILD_DIR)/libbs_metal.a $(RUST_LIB) $(FRAMEWORKS) -o $@

clean:
	rm -rf $(BUILD_DIR)

.PHONY: all clean
