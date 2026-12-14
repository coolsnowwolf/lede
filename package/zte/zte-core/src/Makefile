# SPDX-License-Identifier: GPL-2.0-only
CC ?= gcc
LD_CC ?= $(CC)
AR ?= ar
CFLAGS ?= -O2

override CFLAGS += -std=c11 -D_GNU_SOURCE -g -fno-omit-frame-pointer \
	-Wall -Wextra -ffunction-sections -fdata-sections
override LDFLAGS += -Wl,--gc-sections

LIB_OBJS := \
	zte_core_common.o \
	wan_ports.o

all: libztecore.a zte-core zte-client-limits zx279133-wan-ports

libztecore.a: $(LIB_OBJS)
	rm -f $@
	$(AR) rcs $@ $(LIB_OBJS)

zte-core: zte_core_main.o
	$(LD_CC) $(LDFLAGS) -o $@ $^

zte-client-limits: client_limits_main.o client_limits.o libztecore.a
	$(LD_CC) $(LDFLAGS) -o $@ client_limits_main.o client_limits.o libztecore.a

zx279133-wan-ports: wan_ports_main.o libztecore.a
	$(LD_CC) $(LDFLAGS) -o $@ wan_ports_main.o libztecore.a

%.o: %.c zte_core.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

clean:
	rm -f *.o libztecore.a zte-core zte-client-limits zx279133-wan-ports

.PHONY: all clean
