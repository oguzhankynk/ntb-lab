# Builds ntb_seg.ko against a configured kernel tree.
# KDIR defaults to the guest kernel of a qemu-ntb checkout next to this repo.
QEMU_NTB ?= $(abspath $(CURDIR)/../../qemu-ntb)
# (or, with a prebuilt qemu-ntb bundle, its module build kit)
KTREE := $(QEMU_NTB)/third_party/build/linux
KDIR ?= $(if $(wildcard $(KTREE)/Makefile),$(KTREE),$(QEMU_NTB)/third_party/kbuild)

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
