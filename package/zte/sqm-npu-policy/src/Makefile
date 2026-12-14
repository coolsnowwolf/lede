# SPDX-License-Identifier: GPL-2.0-only
CC ?= gcc
LD_CC ?= $(CC)
CFLAGS ?= -O2

override CFLAGS += -std=c11 -D_GNU_SOURCE -g -fno-omit-frame-pointer \
	-Wall -Wextra -ffunction-sections -fdata-sections
override LDFLAGS += -Wl,--gc-sections

CTL_OBJS := \
	sqm_ctl_common.o \
	sqm_ctl_status.o \
	sqm_ctl_conn.o \
	sqm_ctl_policy.o \
	oaf_db.o \
	sqm_hist.o

all: sqm-npu-ctl sqm-npu-autorate

sqm-npu-ctl: $(CTL_OBJS)
	$(LD_CC) $(LDFLAGS) -o $@ $(CTL_OBJS) -lztecore -lm

sqm-npu-autorate: sqm-npu-autorate.o
	$(LD_CC) $(LDFLAGS) -o $@ $^

%.o: %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

sqm_ctl_common.o sqm_ctl_status.o sqm_ctl_conn.o sqm_ctl_policy.o: sqm_ctl_internal.h

clean:
	rm -f *.o sqm-npu-ctl sqm-npu-autorate

.PHONY: all clean
