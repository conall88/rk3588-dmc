obj-m := rk3588_dmc.o

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

dtbo: rk1-dmc.dtbo

rk1-dmc.dtbo: rk1-dmc.dtso
	dtc -@ -I dts -O dtb -o $@ $<

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f rk1-dmc.dtbo

.PHONY: all dtbo clean
