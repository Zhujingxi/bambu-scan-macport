CXX := xcrun clang++
AR  := xcrun ar
CXXFLAGS := -ObjC++ -std=c++17 -arch arm64 -O2 -Wall -Wextra -fobjc-arc -I../../include

all: libbs_sr.a

bs_sr.o: bs_sr.mm bs_sr.h ../../include/bambuscan_protocol.h
	$(CXX) $(CXXFLAGS) -c bs_sr.mm -o bs_sr.o

libbs_sr.a: bs_sr.o
	$(AR) rcs libbs_sr.a bs_sr.o

clean:
	rm -f bs_sr.o libbs_sr.a

.PHONY: all clean
