# SPDX-License-Identifier: GPL-2.0
# Lullaby - standalone kernel module (single lullaby.ko, same .ko loads driver scheme).

obj-m := lullaby.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f Module.symvers modules.order

install: all
	$(MAKE) -C $(KDIR) M=$(PWD) modules_install
	depmod -a

load: all
	sudo insmod lullaby.ko dev_base=0

unload:
	sudo rmmod lullaby

reload: unload load

dmesg:
	sudo dmesg -T -l err,warn,info | grep -i lullaby | tail -50

.PHONY: all clean install load unload reload dmesg
