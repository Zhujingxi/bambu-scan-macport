CC = clang
AR = ar
CFLAGS = -arch arm64 -mmacosx-version-min=14.0 -fobjc-arc -O2 -Wall -Wextra -Werror -I../../include -I.
CFLAGS_C = -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror -std=c11 -I../../include -I.

all: libbs_wlan.a

bs_wlan.o: bs_wlan.m bs_wlan.h bs_wlan_wire.h ../../include/bambuscan_protocol.h
	$(CC) $(CFLAGS) -c bs_wlan.m -o bs_wlan.o

bs_wlan_server.o: bs_wlan_server.c bs_wlan.h bs_wlan_wire.h ../../include/bambuscan_protocol.h ../../include/bambuscan_unix_ipc.h
	$(CC) $(CFLAGS_C) -c bs_wlan_server.c -o bs_wlan_server.o

libbs_wlan.a: bs_wlan.o bs_wlan_server.o
	$(AR) rcs libbs_wlan.a bs_wlan.o bs_wlan_server.o

clean:
	rm -f bs_wlan.o bs_wlan_server.o libbs_wlan.a
