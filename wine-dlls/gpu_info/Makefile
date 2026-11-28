MINGW_CXX ?= $(shell command -v x86_64-w64-mingw32-g++ 2>/dev/null || echo /opt/homebrew/bin/x86_64-w64-mingw32-g++)
CXXFLAGS  := -std=c++17 -O2 -Wall -Wextra -Werror
LDFLAGS   := -shared -static -static-libgcc -static-libstdc++ -Wl,--enable-stdcall-fixup -Wl,--out-implib,libgpu_info.a -lkernel32

all: gpu_info.dll

gpu_info.dll: gpu_info.cpp gpu_info.def ../rc_super_resolution/stamp_wine_builtin.py
	$(MINGW_CXX) $(CXXFLAGS) -shared gpu_info.cpp gpu_info.def $(LDFLAGS) -o $@
	python3 ../rc_super_resolution/stamp_wine_builtin.py $@

clean:
	rm -f gpu_info.dll libgpu_info.a *.o

.PHONY: all clean
