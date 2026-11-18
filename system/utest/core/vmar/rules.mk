# Copyright 2016 The Fuchsia Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_TYPE := usertest

MODULE_USERTEST_GROUP := core

MODULE_SRCS += \
    $(LOCAL_DIR)/vmar.cpp

# zx_vmar_op_range answers ZX_ERR_NOT_SUPPORTED without the user pager, so its
# cases have nothing to exercise there.
ifeq (true,$(call TOBOOL,$(WITH_USER_PAGER)))
MODULE_SRCS += \
    $(LOCAL_DIR)/vmar-op-range.cpp
endif

MODULE_NAME := vmar-test

MODULE_LIBS := \
	system/ulib/c \
	system/ulib/zircon \
	system/ulib/fdio \
    system/ulib/unittest \

MODULE_STATIC_LIBS := \
	system/ulib/fbl \

include make/module.mk
