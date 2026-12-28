// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026, One4Lots. All rights reserved.
 *
 * Clock IDs for the curtana VIDEO CC.
 */

#ifndef _DT_BINDINGS_CLK_QCOM_VIDEO_CC_CURTANA_H
#define _DT_BINDINGS_CLK_QCOM_VIDEO_CC_CURTANA_H

/* VIDEO_CC clocks */
#define VIDEO_PLL0						0
#define VIDEO_CC_VCODEC0_AXI_CLK				1
#define VIDEO_CC_VCODEC0_CORE_CLK				2
#define VIDEO_CC_VENUS_AHB_CLK					3
#define VIDEO_CC_VENUS_CLK_SRC					4
#define VIDEO_CC_VENUS_CTL_AXI_CLK				5
#define VIDEO_CC_VENUS_CTL_CORE_CLK				6
#define VIDEO_CC_XO_CLK						7

/* VIDEO_CC GDSCs */
#define VENUS_GDSC						0
#define VCODEC0_GDSC						1

#endif /* _DT_BINDINGS_CLK_QCOM_VIDEO_CC_CURTANA_H */
