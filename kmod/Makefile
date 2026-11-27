# Builds ntb_seg.ko against a configured kernel tree.
# KDIR defaults to the guest kernel of a qemu-ntb checkout next to this repo.
QEMU_NTB ?= $(abspath $(CURDIR)/../../qemu-ntb)
KDIR ?= $(QEMU_NTB)/third_party/build/linux

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
