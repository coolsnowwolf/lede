# SPDX-License-Identifier: GPL-2.0-only
CC ?= gcc
LD_CC ?= $(CC)
CFLAGS ?= -O2

override CFLAGS += -std=c11 -D_GNU_SOURCE -g -fno-omit-frame-pointer \
	-Wall -Wextra -ffunction-sections -fdata-sections
override LDFLAGS += -Wl,--gc-sections

POND_OBJS := uci_cfg.o omci_mib.o omci_flow.o epon_oam.o pon_peers.o fttr_event.o main.o
PONCTL_OBJS := uci_cfg.o pon_peers.o ponctl.o
PONCAL_OBJS := uci_cfg.o pon_calibrate.o pon_calib_bin.o pon_calib_jffs2.o

all: zte-pond zte-ponctl zte-pon-calibrate

zte-pond: $(POND_OBJS)
	$(LD_CC) $(LDFLAGS) -o $@ $(POND_OBJS) -lm

zte-ponctl: $(PONCTL_OBJS)
	$(LD_CC) $(LDFLAGS) -o $@ $(PONCTL_OBJS) -lm

zte-pon-calibrate: $(PONCAL_OBJS)
	$(LD_CC) $(LDFLAGS) -o $@ $(PONCAL_OBJS) -lztecore -lz -lm

%.o: %.c zte_pond.h fttr_event.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

clean:
	rm -f *.o zte-pond zte-ponctl zte-pon-calibrate

.PHONY: all clean
