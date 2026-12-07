obj-m := colorful-n14-wmi.o

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build

# CachyOS kernels are usually built with clang; modules must use the same compiler.
ifneq ($(shell grep -s '^CONFIG_CC_IS_CLANG=y' $(KDIR)/.config),)
  KBUILD_LLVM := LLVM=1
endif

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_LLVM) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_LLVM) clean

install: all
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_LLVM) modules_install
	depmod -a $(KVER)

.PHONY: all clean install
