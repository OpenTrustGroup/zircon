# SPDX-License-Identifier: MIT

# Copyright 2026 Open Trust Group. All rights reserved.
# Copyright 2018 GoldenRiver Technology Co., Ltd.
#
# Use of this source code is governed by a MIT-style
# license that can be found in the LICENSE file or at
# https://opensource.org/licenses/MIT

# The modules of Nebula's venus hypervisor (HEE) on the QEMU board, which the
# venus-hee and venus-ci projects share, as GRT's kernel/project/virtual/venus/
# hee.mk is. It is GRT's list less what NORA leaves out: the TEE (Trusty and its
# secure monitor), and the parts of GRT's own that this tree does not carry
# (thyper, nbl_trace, watchdog, toolkit, devicetree). It adds what garnet's
# build links and what devmgr starts here.

KERNEL_DEFINES += WITH_DEBUG_LINEBUFFER=1

# garnet's appmgr serves the service directory itself on the directory request
# devmgr gives it, not as "svc" within it.
USER_DEFINES += DEVMGR_APPMGR_SERVES_SVC=1

MODULES += \
    kernel/lib/userboot \
    kernel/lib/debuglog \
    kernel/lib/ktrace \
    kernel/lib/mtrace \
    kernel/object \
    kernel/syscalls \

# crashanalyzer: devmgr starts it for a process's unhandled exception, and
# it answers a backtrace request (crashlogger_request_backtrace, garnet's
# Rust debug crate) by printing the backtrace and resuming the thread.
MODULES += \
    system/core/crashanalyzer \
    system/core/crashlogger \
    system/core/crashsvc \
    system/core/devmgr \
    system/core/userboot \

MODULES += \
    system/dev/misc/builtin \
    system/dev/misc/console \
    system/dev/misc/cpufreq \
    system/dev/misc/ktrace \
    system/dev/misc/sysinfo \

MODULES += \
    system/uapp/dlog \
    system/uapp/driverctl \
    system/uapp/fs-fsck \
    system/uapp/fs-mkfs \
    system/uapp/fs-mount \
    system/uapp/fs-umount \
    system/uapp/iochk \
    system/uapp/psutils \
    system/uapp/runtests \
    system/uapp/traceme \
    third_party/uapp/dash \

# The user libraries garnet's venus-hee build links.
MODULES += \
    system/ulib/async \
    system/ulib/async-loop \
    system/ulib/async-testutils \
    system/ulib/audio-proto-utils \
    system/ulib/audio-utils \
    system/ulib/bitmap \
    system/ulib/block-client \
    system/ulib/ddk \
    system/ulib/ddktl \
    system/ulib/dispatcher-pool \
    system/ulib/driver \
    system/ulib/fbl \
    system/ulib/fdio \
    system/ulib/fidl \
    system/ulib/fs \
    system/ulib/fs-management \
    system/ulib/hid \
    system/ulib/hid-parser \
    system/ulib/launchpad \
    system/ulib/loader-service \
    system/ulib/mdi \
    system/ulib/pretty \
    system/ulib/region-alloc \
    system/ulib/sync \
    system/ulib/syslog \
    system/ulib/trace \
    system/ulib/trace-engine \
    system/ulib/trace-provider \
    system/ulib/trace-reader \
    system/ulib/virtio \
    system/ulib/vmofs \
    system/ulib/zx \
    system/ulib/zxcpp \
    third_party/ulib/backtrace \
    third_party/ulib/linenoise \
    third_party/ulib/ngunwind \

# GRT's PCI bus and AHCI disk, as its venus-hee has them.
MODULES += \
    kernel/dev/pcie \
    system/dev/bus/pci \
    system/dev/block/ahci \

MODULES += \
    third_party/uapp/kilo \
    third_party/ulib/uboringssl \

MODULES += \
    system/uapp/trace-example \

# The unit tests, as GRT's venus/hee.mk builds them: every system/utest
# directory, core-tests among them, less those GRT leaves out.
ifeq ($(call TOBOOL,$(DISABLE_UTEST)),false)
MODULES += $(patsubst %/rules.mk,%,$(wildcard system/utest/*/rules.mk))
MODULES += $(patsubst %/rules.mk,%,$(wildcard system/utest/core/*/rules.mk))
MODULES := $(filter-out system/utest/blobfs, $(MODULES))
MODULES := $(filter-out system/utest/blobfs-bench, $(MODULES))
MODULES := $(filter-out system/utest/driver-tests, $(MODULES))
MODULES := $(filter-out system/utest/ethernet, $(MODULES))
MODULES := $(filter-out system/utest/fs, $(MODULES))
MODULES := $(filter-out system/utest/fs-management, $(MODULES))
MODULES := $(filter-out system/utest/fvm, $(MODULES))
MODULES := $(filter-out system/utest/fvm-host, $(MODULES))
MODULES := $(filter-out system/utest/pty, $(MODULES))
MODULES := $(filter-out system/utest/ramdisk, $(MODULES))
MODULES := $(filter-out system/utest/zxcrypt, $(MODULES))
# system/utest/stdio-test
MODULES += system/uapp/lsusb
endif

# With LEGACY_ULIB, the April 2018 libraries garnet uses (system/legacy),
# which Zircon exports for the Fuchsia build in place of its own.
ifeq ($(LEGACY_ULIB),1)
MODULES += $(patsubst %/rules.mk,%,$(wildcard system/legacy/ulib/*/rules.mk))
endif

EXTRA_BUILDDEPS += $(USER_BOOTDATA)
