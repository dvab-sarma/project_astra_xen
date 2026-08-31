/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * xen/arch/arm/firmware/scmi-smc.c
 *
 * ARM System Control and Management Interface (SCMI) over SMC
 * Generic handling layer
 *
 * Andrei Cherechesu <andrei.cherechesu@nxp.com>
 * Copyright 2024 NXP
 */

#include <xen/acpi.h>
#include <xen/device_tree.h>
#include <xen/domain_page.h>
#include <xen/errno.h>
#include <xen/init.h>
#include <xen/iocap.h>
#include <xen/lib.h>
#include <xen/mm.h>
#include <xen/param.h>
#include <xen/sched.h>
#include <xen/types.h>
#include <xen/vmap.h>

#include <asm/device.h>
#include <asm/firmware/sci.h>
#include <asm/io.h>
#include <asm/p2m.h>
#include <asm/page.h>
#include <asm/smccc.h>
#include <asm/system.h>

#define SCMI_SMC_ID_PROP   "arm,smc-id"

static bool __ro_after_init opt_scmi_smc_passthrough;
boolean_param("scmi-smc-passthrough", opt_scmi_smc_passthrough);

static uint32_t __ro_after_init scmi_smc_id;
static struct domain __read_mostly *scmi_dom;

/* Host SRAM mailbox and the GPA advertised to Dom0. */
static paddr_t scmi_shmem_pa, scmi_shmem_gpa;
static unsigned int scmi_shmem_len = 256;
static void __iomem *scmi_host_shmem;
static unsigned int scmi_doorbell_count;

void __init scmi_smc_set_shmem(paddr_t pa, paddr_t gpa, unsigned int len)
{
    scmi_shmem_pa = pa;
    scmi_shmem_gpa = gpa;
    if ( len && len <= 256 )
        scmi_shmem_len = len;

    if ( scmi_host_shmem )
        iounmap(scmi_host_shmem);

    scmi_host_shmem = ioremap_nocache(pa, PAGE_SIZE);

    /*
     * Upstream TF-A rk3588 plat_sip_calls() handles RK_SIP_SCMI_AGENT0
     * (0x82000010) and always returns 0 after scmi_smt_fastcall_smc_entry.
     * Vendor BL31 without that case (or that rejects EL2) returns SMC_UNK
     * and never sets CHANNEL_FREE. Probe now so the log is not buried
     * in Linux SCMI timeouts.
     */
    {
        struct arm_smccc_res res;
        uint32_t st = 0;

        if ( scmi_host_shmem )
            st = readl(scmi_host_shmem + 4);

        dsb(sy);
        arm_smccc_1_1_smc(scmi_smc_id ? scmi_smc_id : 0x82000010,
                          0, 0, 0, 0, 0, 0, 0, &res);
        dsb(sy);

        if ( scmi_host_shmem )
        {
            uint32_t post = readl(scmi_host_shmem + 4);

            printk(XENLOG_INFO
                   "SCMI: EL3 probe fid=0x%x pre_st=0x%"PRIx32
                   " a0=0x%lx post_st=0x%"PRIx32
                   " (0=ATF handled, -1=no SCMI in BL31)\n",
                   scmi_smc_id ? scmi_smc_id : 0x82000010,
                   st, res.a0, post);
            /* Probe may set SMT_STATUS_ERROR if the channel was still FREE. */
            writel(0x1, scmi_host_shmem + 4);
        }
        else
            printk(XENLOG_INFO
                   "SCMI: EL3 probe fid=0x%x a0=0x%lx\n",
                   scmi_smc_id ? scmi_smc_id : 0x82000010, res.a0);
    }
}

/*
 * Copy between a guest RAM page and a bounce buffer. SRAM / MMIO MFNs
 * are not in Xen's directmap — map_domain_page() will ASSERT on them.
 */
static void scmi_shmem_copy_ram(mfn_t mfn, uint32_t *buf, bool to_mfn)
{
    uint8_t *p;

    if ( mfn_eq(mfn, INVALID_MFN) || !mfn_valid(mfn) )
        return;

    p = map_domain_page(mfn);
    if ( to_mfn )
        memcpy(p, buf, scmi_shmem_len);
    else
        memcpy(buf, p, scmi_shmem_len);
    unmap_domain_page(p);
}

/*
 * Check if provided SMC Function Identifier matches the one known by the SCMI
 * layer, as read from DT prop 'arm,smc-id' during initialiation.
 */
static bool scmi_is_valid_smc_id(uint32_t fid)
{
    return (fid == scmi_smc_id);
}

/*
 * Generic handler for SCMI-SMC requests, currently only forwarding the
 * request to FW running at EL3 if it came from the hardware domain.
 * Called from the vSMC layer for SiP SMCs, since SCMI calls are usually
 * provided this way.
 *
 * Returns true if SMC was handled (regardless of response), false otherwise.
 */
static bool scmi_handle_smc(struct cpu_user_regs *regs)
{
    uint32_t fid = (uint32_t)get_user_reg(regs, 0);
    struct arm_smccc_res res;
    uint32_t buf[64];
    p2m_type_t p2mt = p2m_invalid;
    mfn_t guest_mfn = INVALID_MFN;
    mfn_t host_mfn = INVALID_MFN;
    uint32_t pre_st = 0, post_st = 0;
    unsigned int n;
    bool bounce = false;

    if ( !scmi_is_valid_smc_id(fid) )
        return false;

    /* Only the hardware domain should use SCMI calls */
    if ( scmi_dom != current->domain )
    {
        gdprintk(XENLOG_WARNING, "SCMI: Unprivileged access attempt\n");
        return false;
    }

    if ( scmi_shmem_pa )
        host_mfn = maddr_to_mfn(scmi_shmem_pa);

    if ( scmi_shmem_gpa )
        guest_mfn = p2m_lookup(current->domain,
                               gaddr_to_gfn(scmi_shmem_gpa), &p2mt);

    /*
     * Zero-copy: guest GPA already maps the host SRAM ATF uses.
     * Bounce only a true RAM dummy page — never SRAM (not in the
     * directmap; map_domain_page() ASSERTs).
     */
    bounce = !mfn_eq(guest_mfn, INVALID_MFN) &&
             !mfn_eq(guest_mfn, host_mfn) &&
             p2m_is_ram(p2mt) && mfn_valid(guest_mfn);

    if ( bounce )
        scmi_shmem_copy_ram(guest_mfn, buf, false);

    if ( scmi_host_shmem )
    {
        unsigned int i;

        pre_st = readl(scmi_host_shmem + 4);
        if ( bounce )
        {
            for ( i = 0; i < scmi_shmem_len; i += 4 )
                writel(buf[i / 4], scmi_host_shmem + i);
        }
    }

    dsb(sy);

    /*
     * Evaluate the guest's registers into plain locals before calling
     * arm_smccc_1_1_smc(). That macro pins its arguments into
     * register-asm variables (e.g. arg0 -> x0) that GCC is only
     * guaranteed to reload right before the "smc" instruction. Passing
     * live get_user_reg() calls directly as arguments interleaves that
     * pinning with calls that themselves clobber x0-x7 for their own
     * argument/return values, and the compiler can lose track of fid
     * entirely -- observed in practice as x0 at the smc instruction
     * still holding get_user_reg(regs, 7)'s return value instead of
     * fid, so EL3 dispatches on the wrong function ID.
     */
    {
        unsigned long a1 = get_user_reg(regs, 1);
        unsigned long a2 = get_user_reg(regs, 2);
        unsigned long a3 = get_user_reg(regs, 3);
        unsigned long a4 = get_user_reg(regs, 4);
        unsigned long a5 = get_user_reg(regs, 5);
        unsigned long a6 = get_user_reg(regs, 6);
        unsigned long a7 = get_user_reg(regs, 7);

        arm_smccc_1_1_smc(fid, a1, a2, a3, a4, a5, a6, a7, &res);
    }

    dsb(sy);

    if ( scmi_host_shmem )
    {
        unsigned int i;

        post_st = readl(scmi_host_shmem + 4);
        if ( bounce )
        {
            for ( i = 0; i < scmi_shmem_len; i += 4 )
                buf[i / 4] = readl(scmi_host_shmem + i);
        }
    }

    if ( bounce )
        scmi_shmem_copy_ram(guest_mfn, buf, true);

    n = scmi_doorbell_count++;
    if ( n < 8 )
        printk(XENLOG_INFO
               "SCMI: doorbell#%u gpa=0x%"PRIpaddr" mfn=0x%lx"
               " p2mt=%d bounce=%d pre_st=0x%"PRIx32" a0=0x%lx"
               " post_st=0x%"PRIx32"\n",
               n, scmi_shmem_gpa, (unsigned long)mfn_x(guest_mfn), p2mt,
               bounce, pre_st, res.a0, post_st);

    set_user_reg(regs, 0, res.a0);
    set_user_reg(regs, 1, res.a1);
    set_user_reg(regs, 2, res.a2);
    set_user_reg(regs, 3, res.a3);

    return true;
}

static int
scmi_smc_domain_sanitise_config(struct xen_domctl_createdomain *config)
{
    if ( config->arch.arm_sci_type != XEN_DOMCTL_CONFIG_ARM_SCI_NONE &&
         config->arch.arm_sci_type != XEN_DOMCTL_CONFIG_ARM_SCI_SCMI_SMC )
        return -EINVAL;

    return 0;
}

static int scmi_smc_domain_init(struct domain *d,
                                struct xen_domctl_createdomain *config)
{
    /*
     * scmi_passthrough is not enabled:
     * - proceed only for hw_domain
     * - fail if guest domain has SCMI enabled.
     */
    if ( !opt_scmi_smc_passthrough && !is_hardware_domain(d) )
    {
        if ( config->arch.arm_sci_type == XEN_DOMCTL_CONFIG_ARM_SCI_SCMI_SMC )
            return -EINVAL;
        else
            return 0;
    }
    /*
     * scmi_passthrough is enabled:
     * - ignore hw_domain
     * - proceed only for domain with SCMI enabled.
     */
    if ( opt_scmi_smc_passthrough &&
         (config->arch.arm_sci_type == XEN_DOMCTL_CONFIG_ARM_SCI_NONE ||
          is_hardware_domain(d)) )
        return 0;

    if ( scmi_dom )
        return -EEXIST;

    scmi_dom = d;
    d->arch.sci_enabled = true;
    printk(XENLOG_DEBUG "SCMI: %pd init\n", d);
    return 0;
}

static void scmi_smc_domain_destroy(struct domain *d)
{
    if ( scmi_dom && scmi_dom != d )
        return;

    scmi_dom = NULL;
    d->arch.sci_enabled = false;
    printk(XENLOG_DEBUG "SCMI: %pd destroy\n", d);
}

/*
 * Handle Dom0 SCMI SMC specific DT nodes
 *
 * if scmi_smc_passthrough=false:
 * - Copy SCMI nodes into Dom0 device tree.
 * if scmi_smc_passthrough=true:
 * - skip SCMI nodes from Dom0 DT
 * - give dom0 control access to SCMI shmem MMIO, so SCMI can be passed
 *   through to guest.
 */
static bool scmi_smc_dt_handle_node(struct domain *d,
                                    struct dt_device_node *node)
{
    static const struct dt_device_match shmem_matches[] __initconst = {
        DT_MATCH_COMPATIBLE("arm,scmi-shmem"),
        { /* sentinel */ },
    };
    static const struct dt_device_match scmi_matches[] __initconst = {
        DT_MATCH_PATH("/firmware/scmi"),
        { /* sentinel */ },
    };

    /* skip scmi shmem node for dom0 if scmi not enabled */
    if ( dt_match_node(shmem_matches, node) && !sci_domain_is_enabled(d) )
    {
        dt_dprintk("Skip scmi shmem node\n");
        return true;
    }

    /*
     * skip scmi node for dom0 if scmi not enabled, but give dom0 control
     * access to SCMI shmem
     */
    if ( dt_match_node(scmi_matches, node) && !sci_domain_is_enabled(d) )
    {
        struct dt_device_node *shmem_node;
        const __be32 *prop;
        uint64_t paddr, size;
        int ret;

        /* give dom0 control access to SCMI shmem */
        prop = dt_get_property(node, "shmem", NULL);
        if ( !prop )
            return true;

        shmem_node = dt_find_node_by_phandle(be32_to_cpu(*prop));
        if ( !shmem_node )
            return true;

        ret = dt_device_get_address(shmem_node, 0, &paddr, &size);
        if ( ret )
            return true;

        ret = iomem_permit_access(d, paddr_to_pfn(paddr),
                                  paddr_to_pfn(paddr + size - 1));
        if ( ret )
            printk(XENLOG_WARNING
                     "SCMI: Failed to give access to SCMI shmem with code: %d\n", ret);

        dt_dprintk("Skip scmi node\n");
        return true;
    }

    return false;
}

static int __init scmi_check_smccc_ver(void)
{
    if ( smccc_ver < ARM_SMCCC_VERSION_1_1 )
    {
        printk(XENLOG_WARNING
               "SCMI: No SMCCC 1.1 support, SCMI calls forwarding disabled\n");
        return -ENOSYS;
    }

    return 0;
}

static const struct sci_mediator_ops scmi_smc_ops = {
    .handle_call = scmi_handle_smc,
    .domain_sanitise_config = scmi_smc_domain_sanitise_config,
    .domain_init = scmi_smc_domain_init,
    .domain_destroy = scmi_smc_domain_destroy,
    .dom0_dt_handle_node = scmi_smc_dt_handle_node,
};

/* Initialize the SCMI layer based on SMCs and Device-tree */
static int __init scmi_dom0_init(struct dt_device_node *dev, const void *data)
{
    int ret;

    if ( !acpi_disabled )
    {
        printk(XENLOG_WARNING "SCMI is not supported when using ACPI\n");
        return -EINVAL;
    }

    ret = scmi_check_smccc_ver();
    if ( ret )
        return ret;

    ret = dt_property_read_u32(dev, SCMI_SMC_ID_PROP, &scmi_smc_id);
    if ( !ret )
    {
        printk(XENLOG_ERR "SCMI: No valid \"%s\" property in \"%s\" DT node\n",
               SCMI_SMC_ID_PROP, dt_node_full_name(dev));
        return -ENOENT;
    }

    ret = sci_register(&scmi_smc_ops);
    if ( ret )
    {
        printk(XENLOG_ERR "SCMI: mediator already registered (ret = %d)\n",
               ret);
        return ret;
    }

    printk(XENLOG_INFO "Using SCMI with SMC ID: 0x%x\n", scmi_smc_id);

    return 0;
}

static const struct dt_device_match scmi_smc_match[] __initconst = {
    DT_MATCH_COMPATIBLE("arm,scmi-smc"),
    { /* sentinel */ },
};

DT_DEVICE_START(scmi_smc, "SCMI SMC DOM0", DEVICE_FIRMWARE)
    .dt_match = scmi_smc_match,
    .init = scmi_dom0_init,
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
