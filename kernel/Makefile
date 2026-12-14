# SPDX-License-Identifier: GPL-2.0-or-later
# Out-of-tree build of the udf26 kernel module: make [KDIR=/path/to/kernel/build]
ifneq ($(KERNELRELEASE),)
include $(obj)/Kbuild                   # (read by Linux before 2.6.10, that knows no Kbuild)
else
KDIR ?= /lib/modules/$(shell uname -r)/build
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

.PHONY: all clean install
endif
