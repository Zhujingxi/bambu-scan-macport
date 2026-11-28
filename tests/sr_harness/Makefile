CXX      := xcrun clang++
MINGW_CXX ?= $(shell command -v x86_64-w64-mingw32-g++ 2>/dev/null || echo /opt/homebrew/bin/x86_64-w64-mingw32-g++)
CXXFLAGS := -std=c++17 -arch arm64 -O2 -Wall -Wextra -I../../include -I../../native/sr-runtime
LDFLAGS  := ../../native/sr-runtime/libbs_sr.a -framework Metal -framework MetalPerformanceShaders -framework Foundation

all: sr_test_server sr_native_test sr_test.exe

sr_test_server: sr_test_server.cpp ../../native/sr-runtime/libbs_sr.a
	$(CXX) $(CXXFLAGS) sr_test_server.cpp $(LDFLAGS) -lpthread -o sr_test_server

sr_native_test: sr_native_test.cpp ../../native/sr-runtime/libbs_sr.a
	$(CXX) $(CXXFLAGS) sr_native_test.cpp $(LDFLAGS) -o sr_native_test

sr_test.exe: sr_test.cpp
	$(MINGW_CXX) -std=c++17 -O2 -Wall -Wextra -static -static-libgcc -static-libstdc++ sr_test.cpp -lkernel32 -o sr_test.exe

clean:
	rm -f sr_test_server sr_native_test sr_test.exe

.PHONY: all clean
