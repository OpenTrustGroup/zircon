# Copyright 2026 Open Trust Group. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

# The hypervisor (HEE) of Nebula's venus system on the QEMU board: the
# project garnet's venus-hee build reads, with the user-space interfaces of
# GRT's zircon that open-ddk publishes. Its modules are in
# kernel/project/virtual/venus/hee.mk, as GRT's are.

ARCH := arm64
TARGET := arm64

# No user pager, as GRT's venus-hee: venus-ci is the project with it.

include kernel/project/virtual/test.mk

include kernel/project/virtual/venus/hee.mk
