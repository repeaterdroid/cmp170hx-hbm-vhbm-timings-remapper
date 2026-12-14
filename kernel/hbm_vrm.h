// SPDX-License-Identifier: GPL-2.0-only
#ifndef GPU_UNLOCK_HBM_VRM_H
#define GPU_UNLOCK_HBM_VRM_H

#include <linux/ioport.h>
#include <linux/pci.h>

void gu_hbm_vrm_apply(struct pci_dev *pdev, void __iomem *bar, resource_size_t bar_len);

#endif /* GPU_UNLOCK_HBM_VRM_H */
