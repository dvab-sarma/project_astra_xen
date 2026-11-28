/* SPDX-License-Identifier: GPL-2.0-only
 *
 * PCI host bridge driver for the Rockchip RK3588 DesignWare PCIe controller.
 * Based on xen/arch/arm/pci/pci-host-rcar4.c
 *
 * Xen does not do PHY/clock/reset/link-training here - Dom0's Linux driver
 * brings the physical link up. This driver only needs to let Xen decode
 * config-space accesses through the DWC iATU, same as pci-host-rcar4.c.
 *
 * Copyright (C) 2026 Venkata Atchuta Bheemeswara Sarma Darbha
 */

#include <xen/init.h>
#include <xen/pci.h>

#include <asm/device.h>
#include <asm/io.h>
#include <asm/pci.h>

#include "pci-designware.h"

static int __init rockchip_cfg_reg_index(struct dt_device_node *np)
{
    return dt_property_match_string(np, "reg-names", "dbi");
}

static int __init rockchip_child_cfg_reg_index(struct dt_device_node *np)
{
    return dt_property_match_string(np, "reg-names", "config");
}

/* Root port's own config space (the "dbi" window). */
static const struct pci_ecam_ops rockchip_pcie_ops = {
    .bus_shift  = 20,
    .cfg_reg_index = rockchip_cfg_reg_index,
    .pci_ops    = {
        .map_bus                = pci_ecam_map_bus,
        .read                   = pci_generic_config_read,
        .write                  = pci_generic_config_write,
        .need_p2m_hwdom_mapping = pci_ecam_need_p2m_hwdom_mapping,
        .init_bus_range         = pci_generic_init_bus_range,
    }
};

/* Downstream bus config space, accessed via the iATU outbound window. */
static const struct pci_ecam_ops rockchip_pcie_child_ops = {
    .bus_shift  = 20,
    .cfg_reg_index = rockchip_child_cfg_reg_index,
    .pci_ops    = {
        .map_bus                = dw_pcie_child_map_bus,
        .read                   = dw_pcie_child_config_read,
        .write                  = dw_pcie_child_config_write,
        .need_p2m_hwdom_mapping = dw_pcie_child_need_p2m_hwdom_mapping,
        .init_bus_range         = pci_generic_init_bus_range_child,
    }
};

static const struct dt_device_match __initconstrel rockchip_pcie_dt_match[] = {
    { .compatible = "rockchip,rk3588-pcie" },
    {},
};

static int __init pci_host_rockchip_probe(struct dt_device_node *dev,
                                          const void *data)
{
    struct pci_host_bridge *bridge;

    bridge = dw_pcie_host_probe(dev, data, &rockchip_pcie_ops,
                                &rockchip_pcie_child_ops);
    if ( IS_ERR(bridge) )
        return PTR_ERR(bridge);

    /*
     * Dom0's pcie-dw-rockchip owns PHY/clocks/iATU, including after
     * STR. Keep outbound INDEX1 as CFG (do not flip it to TYPE_IO)
     * and let Dom0 use the child "config" window directly.
     */
    bridge->hwdom_direct_child_ecam = true;
    if ( bridge->priv )
    {
        struct dw_pcie_priv *priv = bridge->priv;

        priv->keep_cfg_viewport = true;
    }

    return 0;
}

DT_DEVICE_START(pci_gen, "PCI HOST ROCKCHIP RK3588", DEVICE_PCI_HOSTBRIDGE)
.dt_match = rockchip_pcie_dt_match,
.init = pci_host_rockchip_probe,
DT_DEVICE_END

/*
 * Local variables:
 * mode: C
 * c-file-style: "BSD"
 * c-basic-offset: 4
 * tab-width: 4
 * indent-tabs-mode: nil
 * End:
 */
