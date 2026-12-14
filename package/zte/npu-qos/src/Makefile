# SPDX-License-Identifier: GPL-2.0-only
CC ?= gcc
LD_CC ?= $(CC)
CFLAGS ?= -O2

override CFLAGS += -std=c11 -D_GNU_SOURCE -g -fno-omit-frame-pointer \
	-Wall -Wextra -ffunction-sections -fdata-sections
override LDFLAGS += -Wl,--gc-sections

all: npu-qos

npu-qos: npu_qos.o
	$(LD_CC) $(LDFLAGS) -o $@ $^ -lztecore

%.o: %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

clean:
	rm -f *.o npu-qos

.PHONY: all clean
