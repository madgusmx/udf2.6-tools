# SPDX-License-Identifier: GPL-2.0-or-later
# The udf26 module for Linux 2.2 (and 2.0): make [KDIR=/path/to/the/kernel/source]
# Built with the system's own compiler, in our build machines; the packages carry udf26.o.
KDIR ?= /usr/src/linux
CC = gcc
HERE := $(shell pwd)
OBJS := super.o inode.o dir.o pkt.o xts.o udf26_core.o
# what this gcc takes: -march=i486 from 2.95, -m486 before it
CPU := $(shell $(CC) -march=i486 -S -o /dev/null -xc /dev/null >/dev/null 2>&1 && echo -march=i486 || echo -m486) \
	$(shell $(CC) -mpreferred-stack-boundary=2 -S -o /dev/null -xc /dev/null >/dev/null 2>&1 && echo -mpreferred-stack-boundary=2) \
	$(shell $(CC) -fno-strict-aliasing -S -o /dev/null -xc /dev/null >/dev/null 2>&1 && echo -fno-strict-aliasing)
VERS := $(shell grep -qs '^.define CONFIG_MODVERSIONS 1' $(KDIR)/include/linux/autoconf.h && \
	echo -DMODVERSIONS -include $(KDIR)/include/linux/modversions.h)
CFLAGS_22 = $(CPU) -D__KERNEL__ -DMODULE -I$(KDIR)/include -I$(KDIR)/drivers/scsi $(VERS) -I$(HERE) -I$(HERE)/../core \
	-Wall -Wno-trigraphs -O2 -fomit-frame-pointer -fno-common -Wno-unused -Wno-sign-compare

all: udf26.o

udf26.o: $(OBJS)
	$(LD) -r -o $@ $(OBJS)

%.o: %.c udf26l22.h udf26_port.h
	$(CC) $(CFLAGS_22) -c -o $@ $<

udf26_core.o: ../core/udf26_core.c ../core/udf26_core.h udf26_port.h
	$(CC) $(CFLAGS_22) -c -o $@ ../core/udf26_core.c

clean:
	rm -f *.o
