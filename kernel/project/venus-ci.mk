# SPDX-License-Identifier: MIT

# Copyright 2026 Open Trust Group. All rights reserved.
#
# Use of this source code is governed by a MIT-style
# license that can be found in the LICENSE file or at
# https://opensource.org/licenses/MIT

# The verification venue for the OTG feature port, as nebula's zircon has it:
# venus-hee with the user pager, which the OTG CI image (garnet's venus-ci
# packages) runs its tests on. venus-hee stays without the pager, as GRT's.
# The other switches nebula's venus-ci.mk sets (WITH_VMO_STREAMS,
# FORMAT_DATA_WITH_FXFS and GRT's hypervisor and TEE ones) do not exist in
# this tree.

ARCH := arm64
TARGET := arm64

WITH_USER_PAGER := true

include kernel/project/virtual/test.mk

include kernel/project/virtual/venus/hee.mk
