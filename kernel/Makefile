# SPDX-License-Identifier: GPL-2.0-or-later
# Out-of-tree build of the udf26 kernel module: make [KDIR=/path/to/kernel/build]
ifneq ($(KERNELRELEASE),)
include $(obj)/Kbuild                   # (read by Linux before 2.6.10, that knows no Kbuild)
else
KDIR ?= /lib/modules/$(shell uname -r)/build
ifneq ($(wildcard $(KDIR)/Rules.make),)
# Linux 2.4 has a module of its own: the result is udf26.o, here too
all:
	$(MAKE) -C linux24 KDIR=$(KDIR)
	cp linux24/udf26.o udf26.o
install clean:
	$(MAKE) -C linux24 KDIR=$(KDIR) $@
	$(if $(filter clean,$@),rm -f udf26.o)
else
OLD := $(if $(shell grep -s KBUILD_EXTMOD $(KDIR)/Makefile),,$(if $(shell grep -s SUBDIRS $(KDIR)/Makefile),SUBDIRS=$(CURDIR)))     # (M= came in Linux 2.6.6)

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(OLD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(OLD) clean

# (DKMS and the package do it by themselves; this is for systems without them)
DEST := $(dir $(KDIR))
install: all
	install -d $(DEST)extra
	install -m 644 udf26.ko $(DEST)extra/udf26.ko
	/sbin/depmod -a $(notdir $(patsubst %/,%,$(DEST)))
endif

.PHONY: all clean install
endif
