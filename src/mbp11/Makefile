obj-m := mbp11.o
ccflags-y := -Wall -Wextra -Wno-unused-parameter

KVER ?= $(shell uname -r)

all:
	$(MAKE) -C /lib/modules/$(KVER)/build M=$(CURDIR) modules

clean:
	$(MAKE) -C /lib/modules/$(KVER)/build M=$(CURDIR) clean

.PHONY: all clean
