MINGW_CC := x86_64-w64-mingw32-gcc
MINGW_CXX := x86_64-w64-mingw32-g++
OUT_DIR := ../../build/tests

GLPROBE := $(OUT_DIR)/glprobe.exe
VCOMP_TEST := $(OUT_DIR)/vcomp_test.exe
WSHOT := $(OUT_DIR)/wshot.exe
WUIA := $(OUT_DIR)/wuia.exe
THREADTOP := $(OUT_DIR)/threadtop.exe
GLBENCH := $(OUT_DIR)/glbench.exe
FBOPROBE := $(OUT_DIR)/fboprobe.exe
VKFMTPROBE := $(OUT_DIR)/vkfmtprobe.exe
DXGIPROBE := $(OUT_DIR)/dxgiprobe.exe
DIRRENAME := $(OUT_DIR)/dirrename.exe
DISKSPACE := $(OUT_DIR)/diskspace.exe
GSTEST := $(OUT_DIR)/gstest.exe

EXES := $(GLPROBE) $(VCOMP_TEST) $(WSHOT) $(WUIA) $(THREADTOP) $(GLBENCH) $(FBOPROBE) $(VKFMTPROBE) $(DXGIPROBE) $(GSTEST) $(DIRRENAME) $(DISKSPACE)

all: $(EXES)

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(DIRRENAME): dirrename.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall $< -o $@

$(DISKSPACE): diskspace.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall $< -o $@

$(GLPROBE): glprobe.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall glprobe.c -o $(GLPROBE) -lopengl32 -lgdi32 -luser32

$(VCOMP_TEST): vcomp_test.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall vcomp_test.c -o $(VCOMP_TEST)

$(WSHOT): wshot.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall wshot.c -o $(WSHOT) -lgdi32 -luser32

$(WUIA): wuia.cpp | $(OUT_DIR)
	$(MINGW_CXX) -O2 -Wall -municode wuia.cpp -o $(WUIA) -lole32 -loleaut32 -luuid -luser32

$(THREADTOP): threadtop.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall threadtop.c -o $(THREADTOP) -lpsapi

$(GLBENCH): glbench.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall glbench.c -o $(GLBENCH) -lopengl32 -lgdi32 -luser32

$(FBOPROBE): fboprobe.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall fboprobe.c -o $(FBOPROBE) -lopengl32 -lgdi32 -luser32

$(VKFMTPROBE): vkfmtprobe.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall vkfmtprobe.c -o $(VKFMTPROBE)

$(DXGIPROBE): dxgiprobe.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall dxgiprobe.c -o $(DXGIPROBE) -ldxgi -luuid

$(GSTEST): gstest.c | $(OUT_DIR)
	$(MINGW_CC) -O2 -Wall gstest.c -o $(GSTEST) -lopengl32 -lgdi32 -luser32

clean:
	rm -f $(EXES)

.PHONY: all clean
