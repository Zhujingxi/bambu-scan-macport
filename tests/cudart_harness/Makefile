MINGW_CXX := x86_64-w64-mingw32-g++
OUT_DIR := ../../build/tests
EXE := $(OUT_DIR)/cudart_test.exe
IMP_LIB := $(OUT_DIR)/libcudart64_12.a

all: $(EXE)

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(IMP_LIB): ../../wine-dlls/cudart64_12/cudart64_12.def | $(OUT_DIR)
	x86_64-w64-mingw32-dlltool -d ../../wine-dlls/cudart64_12/cudart64_12.def -l $(IMP_LIB) -D cudart64_12.dll

$(EXE): cudart_test.cpp $(IMP_LIB) | $(OUT_DIR)
	$(MINGW_CXX) -std=c++17 -O2 -Wall -Wextra cudart_test.cpp $(IMP_LIB) -o $(EXE) -lopengl32 -lgdi32 -luser32 -static -static-libgcc -static-libstdc++

clean:
	rm -f $(EXE) $(IMP_LIB)

.PHONY: all clean
