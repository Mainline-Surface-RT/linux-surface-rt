/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_ARM_DMA_WC_H
#define __ASM_ARM_DMA_WC_H

#include <linux/types.h>

struct device;
struct sg_table;

bool arm_dma_prepare_wc_sg(struct device *dev, struct sg_table *sgt);

#endif
