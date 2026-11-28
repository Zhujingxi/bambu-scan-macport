CC = clang
AR = ar
CFLAGS = -arch arm64 -fobjc-arc -O2 -Wall -Wextra -Werror -I../../include -I.

all: libbs_wlan.a

bs_wlan.o: bs_wlan.m bs_wlan.h bs_wlan_wire.h ../../include/bambuscan_protocol.h
	$(CC) $(CFLAGS) -c bs_wlan.m -o bs_wlan.o

libbs_wlan.a: bs_wlan.o
	$(AR) rcs libbs_wlan.a bs_wlan.o

clean:
	rm -f bs_wlan.o libbs_wlan.a
