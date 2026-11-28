/* SPDX-License-Identifier: GPL-2.0-only */
/* Need to be enabled once PCIe PM changes are merged. */
/*
 * xen/arch/arm/platforms/rockchip.c
 *
 * Forward a small allow-list of Rockchip SiP SMCs from the hardware
 * domain to EL3. PVM's pm-domains driver issues ROCKCHIP_SIP_SUSPEND_MODE
 * (0x82000003) on every power-domain toggle.
 *
 * Vendor BL31 (not mainline TF-A) also expects WKUP_SOURCE_CONFIG and
 * SUSPEND_MODE_CONFIG. SLEEP_PIN SIP 0x0b is not what muxes PMIC_SLEEP
 * on RK3588: mainline TF-A writes PMU0IOC GPIO0_A2/A3 to function 1
 * and PMU0GRF_SOC_CON3 source 0x8 (LP_DEEP_LP). POWER is RK806 PWRON
 * -> GPIO0_A7.
 *
 * SCMI (0x82000010) stays in scmi-smc.c. ACCESS_REG / SHARE_MEM /
 * UARTDBG are not forwarded: they take or return host physical addresses
 * or would steal Xen's console UART.
 *
 * Copyright (C) 2026 Venkata Atchuta Bheemeswara Sarma Darbha
 */

#include <xen/sched.h>
#include <xen/vmap.h>

#include <asm/cpufeature.h>
#include <asm/io.h>
#include <asm/mm.h>
#include <asm/pci.h>
#include <asm/platform.h>
#include <asm/regs.h>
#include <asm/smccc.h>

static const char *const rockchip_dt_compat[] __initconst =
{
    "rockchip,rk3588",
    "rockchip,rk3588s",
    "rockchip,rk3588s-orangepi-5-pro",
    NULL
};

/* plat/rockchip + vendor BL31 SiP function IDs (32-bit, owner SIP). */
#define ROCKCHIP_SIP_ATF_VERSION   0x82000001
#define ROCKCHIP_SIP_SUSPEND_MODE  0x82000003
#define ROCKCHIP_SIP_SIP_VERSION   0x8200000a

/* Sub-functions of ROCKCHIP_SIP_SUSPEND_MODE (vendor BL31). */
#define ROCKCHIP_SUSPEND_MODE_CONFIG 0x01
#define ROCKCHIP_WKUP_SOURCE_CONFIG  0x02
/* Same bits as vendor dt-bindings/suspend/rockchip-rk3588.h. */
#define ROCKCHIP_SLP_ARMOFF_DDRPD    (1U << 2)
#define ROCKCHIP_SLP_ARMOFF_LOGOFF   (1U << 3)
#define ROCKCHIP_SLP_PMIC_LP         (1U << 17)
#define ROCKCHIP_SLP_PMU_DBG         (1U << 26)
#define ROCKCHIP_SLP_MODE            (ROCKCHIP_SLP_ARMOFF_DDRPD | \
                                      ROCKCHIP_SLP_PMIC_LP | \
                                      ROCKCHIP_SLP_PMU_DBG)
/* Same bit as mainline TF-A WAKEUP_GPIO0_INT_EN / RKPM_GPIO_WKUP_EN. */
#define ROCKCHIP_GPIO0_WKUP_EN       (1U << 8)

/* Mainline TF-A plat/rockchip/rk3588: PMIC_SLEEP iomux, not SIP 0x0b. */
#define ROCKCHIP_PMU0IOC_BASE        0xfd5f0000UL
#define ROCKCHIP_PMU0GRF_BASE        0xfd588000UL
#define ROCKCHIP_PMU0_GRF_SOC_CON3   0x0c
#define ROCKCHIP_REG_MSK_SHIFT       16
#define ROCKCHIP_BITS_WMASK(bits, msk, shift) \
    (((bits) << (shift)) | ((msk) << ((shift) + ROCKCHIP_REG_MSK_SHIFT)))

static bool rockchip_smc(struct cpu_user_regs *regs)
{
    uint32_t fid = (uint32_t)get_user_reg(regs, 0);
    struct arm_smccc_res res;
    unsigned long a1, a2, a3, a4, a5, a6, a7;

    switch ( fid )
    {
    case ROCKCHIP_SIP_ATF_VERSION:
    case ROCKCHIP_SIP_SUSPEND_MODE:
    case ROCKCHIP_SIP_SIP_VERSION:
        break;
    default:
        /* SCMI and everything else: fall through to sci_handle_call(). */
        return false;
    }

    if ( !cpus_have_const_cap(ARM_SMCCC_1_1) )
    {
        printk_once(XENLOG_WARNING
                    "rockchip: no SMCCC 1.1, dropping SiP 0x%x\n", fid);
        return false;
    }

    if ( !is_hardware_domain(current->domain) )
        return false;

    /*
     * Snapshot guest registers before arm_smccc_1_1_smc(). Passing
     * get_user_reg() as macro arguments can clobber x0-x7 (see
     * scmi-smc.c).
     */
    a1 = get_user_reg(regs, 1);
    a2 = get_user_reg(regs, 2);
    a3 = get_user_reg(regs, 3);
    a4 = get_user_reg(regs, 4);
    a5 = get_user_reg(regs, 5);
    a6 = get_user_reg(regs, 6);
    a7 = get_user_reg(regs, 7);

    arm_smccc_1_1_smc(fid, a1, a2, a3, a4, a5, a6, a7, &res);

    set_user_reg(regs, 0, res.a0);
    set_user_reg(regs, 1, res.a1);
    set_user_reg(regs, 2, res.a2);
    set_user_reg(regs, 3, res.a3);

    return true;
}

#ifdef CONFIG_SYSTEM_SUSPEND
#if 0
static void rockchip_pmic_sleep_mux(void)
{
    void __iomem *ioc, *grf;
    uint32_t ioc0, con3;

    ioc = ioremap_nocache(ROCKCHIP_PMU0IOC_BASE, PAGE_SIZE);
    grf = ioremap_nocache(ROCKCHIP_PMU0GRF_BASE, PAGE_SIZE);
    if ( !ioc || !grf )
    {
        printk(XENLOG_ERR "rockchip: PMU0IOC/GRF ioremap failed\n");
        goto out;
    }

    /*
     * Same writes as TF-A pmu_sleep_config(): GPIO0_A2/A3 function 1
     * (PMIC_SLEEP1/2) and sleep-source LP_DEEP_LP (0x8). SIP 0x0b
     * 0x88 was INVALID_PARAMS on this BL31; the iomux is PMU0IOC,
     * not PMU1_GRF_SOC_CON2 (that stayed 0x7777).
     */
    ioc0 = readl(ioc);
    con3 = readl(grf + ROCKCHIP_PMU0_GRF_SOC_CON3);
    printk("rockchip: PMU0IOC0=0x%x CON3=0x%x before mux\n", ioc0, con3);

    writel(ROCKCHIP_BITS_WMASK(1, 0xf, 8) |
           ROCKCHIP_BITS_WMASK(1, 0xf, 12), ioc);
    writel(ROCKCHIP_BITS_WMASK(0x8, 0xf, 0) |
           ROCKCHIP_BITS_WMASK(0x8, 0xf, 4) |
           ROCKCHIP_BITS_WMASK(0, 0x3, 8),
           grf + ROCKCHIP_PMU0_GRF_SOC_CON3);

    ioc0 = readl(ioc);
    con3 = readl(grf + ROCKCHIP_PMU0_GRF_SOC_CON3);
    printk("rockchip: PMU0IOC0=0x%x CON3=0x%x after mux\n", ioc0, con3);

 out:
    if ( ioc )
        iounmap(ioc);
    if ( grf )
        iounmap(grf);
}
#endif

static void rockchip_system_suspend_prepare(void)
{
    struct arm_smccc_res res;

    if ( !cpus_have_const_cap(ARM_SMCCC_1_1) )
    {
        printk(XENLOG_WARNING "rockchip: no SMCCC 1.1, GPIO0 wake not set\n");
        return;
    }

#if 0
    arm_smccc_1_1_smc(ROCKCHIP_SIP_SUSPEND_MODE, ROCKCHIP_SUSPEND_MODE_CONFIG,
                      ROCKCHIP_SLP_MODE, 0, 0, 0, 0, 0, &res);
    printk("rockchip: TF-A suspend mode a0=%ld\n", res.a0);
#endif

    /*
     * GPIO0 only. Do not OR CPU0_WKUP_EN: that is UART2 IRQ 365, which
     * bounced STR whenever the Xen console had a pending character.
     */
    arm_smccc_1_1_smc(ROCKCHIP_SIP_SUSPEND_MODE, ROCKCHIP_WKUP_SOURCE_CONFIG,
                      ROCKCHIP_GPIO0_WKUP_EN, 0, 0, 0, 0, 0, &res);
    printk("rockchip: TF-A GPIO0 wake a0=%ld\n", res.a0);

#if 0
    rockchip_pmic_sleep_mux();
#endif
}

static void rockchip_system_resume(void)
{
    pci_dw_hosts_resume();
}
#endif

PLATFORM_START(rockchip, "Rockchip RK3588")
    .compatible = rockchip_dt_compat,
    .smc = rockchip_smc,
#ifdef CONFIG_SYSTEM_SUSPEND
    .system_suspend_prepare = rockchip_system_suspend_prepare,
    .system_resume = rockchip_system_resume,
#endif
PLATFORM_END
