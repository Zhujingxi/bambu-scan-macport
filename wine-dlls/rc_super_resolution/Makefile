MINGW_CXX ?= $(shell command -v x86_64-w64-mingw32-g++ 2>/dev/null || echo /opt/homebrew/bin/x86_64-w64-mingw32-g++)
UNIX_CC   ?= xcrun clang

PE_CXXFLAGS   := -std=c++17 -O2 -Wall -Wextra -I../../include
PE_LDFLAGS    := -shared -static -static-libgcc -static-libstdc++ -Wl,--enable-stdcall-fixup -Wl,--out-implib,librc_super_resolution.a -lkernel32
UNIX_CFLAGS   := -arch x86_64 -O2 -Wall -Wextra -I../../include
UNIX_LDFLAGS  := -arch x86_64 -dynamiclib -install_name rc_super_resolution.so -lpthread

all: rc_super_resolution.dll rc_super_resolution.so

rc_super_resolution.dll: rc_super_resolution_pe.cpp rc_super_resolution.def rc_super_resolution_unix.h ../../include/bambuscan_protocol.h stamp_wine_builtin.py
	$(MINGW_CXX) $(PE_CXXFLAGS) -shared rc_super_resolution_pe.cpp rc_super_resolution.def $(PE_LDFLAGS) -o $@
	python3 stamp_wine_builtin.py $@

rc_super_resolution.so: rc_super_resolution_unix.c rc_super_resolution_unix.h ../../include/bambuscan_protocol.h ../../include/bambuscan_unix_ipc.h
	$(UNIX_CC) $(UNIX_CFLAGS) $(UNIX_LDFLAGS) rc_super_resolution_unix.c -o $@

clean:
	rm -f rc_super_resolution.dll rc_super_resolution.so librc_super_resolution.a

.PHONY: all clean
