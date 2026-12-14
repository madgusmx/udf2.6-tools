# SPDX-License-Identifier: GPL-2.0-or-later
# Out-of-tree build of the udf26 kernel module: make [KDIR=/path/to/kernel/build]
ifneq ($(KERNELRELEASE),)
include $(obj)/Kbuild                   # (read by Linux before 2.6.10, that knows no Kbuild)
else
KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

.PHONY: all clean
endif
