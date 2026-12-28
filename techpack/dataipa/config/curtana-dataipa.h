/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Curtana (atoll, IPAv4.2) dataipa feature defines, force-included
 * by the dataipa Kbuild for CONFIG_ARCH_QCOM_CURTANA=y. Mirrors
 * dataipa_vendor_ipav4.h without the vendor-DLKM define (IPA is
 * built into the kernel image, not a vendor module).
 */

#define CONFIG_GSI 1
#define CONFIG_RMNET_IPA3 1
#define CONFIG_RNDIS_IPA 1
#define CONFIG_IPA_WDI_UNIFIED_API 1
#define CONFIG_IPA_CLIENTS_MANAGER 1
#define CONFIG_ECM_IPA 1
