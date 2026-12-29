obj-m := mbp11.o
ccflags-y := -Wall -Wextra -Wno-unused-parameter

KVER ?= $(shell uname -r)
MODULES = /lib/modules/$(KVER)
# DKMS moves the stock module to its archive once the replacement is installed.
I915 = $(firstword $(wildcard $(MODULES)/kernel/drivers/gpu/drm/i915/i915.ko.* \
	/var/lib/dkms/mbp11/original_module/$(KVER)/*/i915.ko.*) \
	$(MODULES)/kernel/drivers/gpu/drm/i915/i915.ko.zst)

all: i915.ko
	$(MAKE) -C $(MODULES)/build M=$(CURDIR) modules

# The stock module without its ftrace list, see noftrace.c. Should a future
# kernel defeat the patch, the plain copy still works, only slower.
i915.ko: noftrace $(I915)
	zstd -dqf $(I915) -o $@
	./noftrace $@ || zstd -dqf $(I915) -o $@

noftrace: noftrace.c
	$(CC) -O2 -Wall -Wextra -o $@ $<

clean:
	$(MAKE) -C $(MODULES)/build M=$(CURDIR) clean
	rm -f noftrace i915.ko

.PHONY: all clean
