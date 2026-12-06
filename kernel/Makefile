# SPDX-License-Identifier: GPL-2.0-or-later
# Out-of-tree build of the udf26 kernel module: make [KDIR=/path/to/kernel/build]
KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

.PHONY: all clean
