MINGW_CC := x86_64-w64-mingw32-gcc
MINGW_CXX := x86_64-w64-mingw32-g++
OUT_DIR := ../../build/tests

GLPROBE := $(OUT_DIR)/glprobe.exe
VCOMP_TEST := $(OUT_DIR)/vcomp_test.exe
WSHOT := $(OUT_DIR)/wshot.exe
WUIA := $(OUT_DIR)/wuia.exe

EXES := $(GLPROBE) $(VCOMP_TEST) $(WSHOT) $(WUIA)

all: $(EXES)

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(GLPROBE): glprobe.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall glprobe.c -o $(GLPROBE) -lopengl32 -lgdi32 -luser32

$(VCOMP_TEST): vcomp_test.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall vcomp_test.c -o $(VCOMP_TEST)

$(WSHOT): wshot.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall wshot.c -o $(WSHOT) -lgdi32 -luser32

$(WUIA): wuia.cpp | $(OUT_DIR)
	$(MINGW_CXX) -O2 -Wall -municode wuia.cpp -o $(WUIA) -lole32 -loleaut32 -luuid -luser32

clean:
	rm -f $(EXES)

.PHONY: all clean
