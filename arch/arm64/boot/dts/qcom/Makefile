# SPDX-License-Identifier: GPL-2.0
# curtana-only kernel: build just the curtana device tree.
dtb-$(CONFIG_ARCH_QCOM_CURTANA)	+= curtana.dtb

ifeq ($(CONFIG_BUILD_ARM64_DT_OVERLAY),y)
dtbo-y += curtana-overlay.dtbo

curtana-overlay.dtbo-base := curtana.dtb
endif
