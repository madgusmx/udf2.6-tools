# SPDX-License-Identifier: GPL-2.0-or-later
# The udf26 module for Linux 2.0: make [KDIR=/path/to/the/kernel/source]
# Built with the system's own compiler, in our build machines; the packages carry udf26.o.
KDIR ?= /usr/src/linux
CC = gcc
HERE := $(shell pwd)
OBJS := super.o inode.o dir.o pkt.o xts.o udf26_core.o
# what this gcc takes: -march=i486 from 2.95, -m486 before it
CPU := $(shell $(CC) -march=i486 -S -o /dev/null -xc /dev/null >/dev/null 2>&1 && echo -march=i486 || echo -m486) \
	$(shell $(CC) -mpreferred-stack-boundary=2 -S -o /dev/null -xc /dev/null >/dev/null 2>&1 && echo -mpreferred-stack-boundary=2) \
	$(shell $(CC) -fno-strict-aliasing -S -o /dev/null -xc /dev/null >/dev/null 2>&1 && echo -fno-strict-aliasing)
# (gcc 2.7, of SuSE 5.3 and 6.0, has no -Wno-sign-compare)
NOSIGN := $(shell $(CC) -Wno-sign-compare -S -o /dev/null -xc /dev/null >/dev/null 2>&1 && echo -Wno-sign-compare)
VERS := $(shell grep -qs '^.define CONFIG_MODVERSIONS 1' $(KDIR)/include/linux/autoconf.h && \
	echo -DMODVERSIONS -include $(KDIR)/include/linux/modversions.h)
CFLAGS_20 = $(CPU) -D__KERNEL__ -DMODULE -I$(KDIR)/include -I$(KDIR)/drivers/scsi $(VERS) -I$(HERE) -I$(HERE)/../linux22 -I$(HERE)/../core \
	-Wall -Wno-trigraphs -O2 -fomit-frame-pointer -fno-common -Wno-unused $(NOSIGN) $(U26_EXTRA)
# (make U26_EXTRA=-DU26_TRACE: each step of the write path on the console, for debugging)

all: udf26.o

udf26.o: $(OBJS)
	$(LD) -r -o $@ $(OBJS)

%.o: %.c udf26l20.h ../linux22/udf26_port.h
	$(CC) $(CFLAGS_20) -c -o $@ $<

udf26_core.o: ../core/udf26_core.c ../core/udf26_core.h ../linux22/udf26_port.h
	$(CC) $(CFLAGS_20) -c -o $@ ../core/udf26_core.c

clean:
	rm -f *.o

pkt.o: ../linux22/pkt.c
xts.o: ../linux22/xts.c
