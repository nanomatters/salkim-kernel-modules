# SPDX-License-Identifier: GPL-2.0-only
ifneq ($(KERNELRELEASE),)

obj-m += ntsync.o
ccflags-y += -include $(src)/include/uapi/linux/ntsync.h

else

KDIR ?= /lib/modules/$(shell uname -r)/build
KBUILD_ARGS ?= $(shell grep -q '^CONFIG_CC_IS_CLANG=y' "$(KDIR)/.config" && printf 'LLVM=1')

.PHONY: all module tests test install rpm rpm-sources clean

all: module tests

module:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_ARGS) modules

tests:
	$(MAKE) -C tests

test: tests
	$(MAKE) -C tests run

install: module
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_ARGS) modules_install

RPM_TOPDIR ?= $(CURDIR)/packages/rpmbuild
RPM_SPEC := ntsync-iocp-dkms.spec

rpm: rpm-sources
	rpmbuild -ba --define "_topdir $(RPM_TOPDIR)" "$(RPM_SPEC)"

rpm-sources:
	mkdir -p "$(RPM_TOPDIR)/SOURCES"
	cp -p ntsync.c Makefile include/uapi/linux/ntsync.h dkms.conf.in \
		LICENSE LICENSES/preferred/GPL-2.0 LICENSES/exceptions/Linux-syscall-note \
		README.md Documentation/ntsync.rst Documentation/iocp.rst "$(RPM_TOPDIR)/SOURCES/"

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_ARGS) clean
	$(MAKE) -C tests clean

endif
