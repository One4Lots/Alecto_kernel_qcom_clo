/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2013-2019, The Linux Foundation. All rights reserved. */

#ifndef __SOC_QCOM_BOOT_STATS_H
#define __SOC_QCOM_BOOT_STATS_H

/*
 * CAF boot-marker infrastructure (place_marker() etc. backed by
 * the CAF boot_stats driver) is not ported; the upstream
 * boot_stats driver in this tree only reports bootloader timings.
 * Markers are purely diagnostic, so provide no-op stubs for
 * callers (e.g. techpack audio apr.c).
 */
static inline void place_marker(const char *name) { }
static inline void update_marker(const char *name) { }
static inline void destroy_marker(const char *name) { }

#endif /* __SOC_QCOM_BOOT_STATS_H */
