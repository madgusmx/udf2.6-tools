# SPDX-License-Identifier: GPL-2.0-or-later
# The udf26 module for Linux 2.4: make [KDIR=/path/to/a/configured/kernel]
# These kernels have no way to build a module outside of their tree: this is it.
KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build
CC = gcc
HERE := $(CURDIR)
OBJS := super.o inode.o dir.o pkt.o xts.o udf26_core.o

# No processor options but the ones the kernel cannot do without: they do not change its structures
ARCH := $(shell uname -m)
ifeq ($(ARCH),x86_64)
CPU := -mno-red-zone -mcmodel=kernel -fno-asynchronous-unwind-tables
else
ifneq ($(filter i%86,$(ARCH)),)
CPU := -msoft-float -march=i486 $(shell $(CC) -mpreferred-stack-boundary=2 -S -o /dev/null -xc /dev/null >/dev/null 2>&1 && echo -mpreferred-stack-boundary=2)
endif
endif
CFLAGS_24 = $(CPU) -D__KERNEL__ -DMODULE -I$(KDIR)/include $(VERS) -I$(HERE) -I$(HERE)/../core \
	-Wall -Wno-trigraphs -O2 -fomit-frame-pointer -fno-strict-aliasing -fno-common -Wno-unused -Wno-sign-compare
VERS := $(shell grep -qs '^.define CONFIG_MODVERSIONS 1' $(KDIR)/include/linux/autoconf.h && test -s $(KDIR)/include/linux/modversions.h && \
	echo -DMODVERSIONS -include $(KDIR)/include/linux/modversions.h)

all: udf26.o

udf26.o: $(OBJS)
	$(LD) $(LDFLAGS_24) -r -o $@ $(OBJS)

%.o: %.c udf26l24.h udf26_port.h
	$(CC) $(CFLAGS_24) -c -o $@ $<

udf26_core.o: ../core/udf26_core.c ../core/udf26_core.h udf26_port.h
	$(CC) $(CFLAGS_24) -c -o $@ $<

DEST := $(DESTDIR)/lib/modules/$(KVER)
install: all
	install -d $(DEST)/extra
	install -m 644 udf26.o $(DEST)/extra/udf26.o
	/sbin/depmod -a $(KVER)

clean:
	rm -f *.o

.PHONY: all install clean
