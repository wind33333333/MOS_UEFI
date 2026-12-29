#include "../x64/acpi.h"
#include "../include/printk.h"
#include "../include/slub.h"
#include "../include/vmalloc.h"
#include "../include/ioapic.h"

/**
 * @file ioapic_init.c
 * @brief IOAPIC 子系统启动探测与平台设备注册入口（对应 init/ioapic_init.c）
 *
 * 相比旧版的两遍扫描 + ioapic_info_t 全局数组方案，接入 platform_bus 后彻底精简为单遍扫描：
 *   1. 安全禁用传统双 8259A PIC 与 8254 PIT；
 *   2. 注册 ioapic_driver 到 platform_bus；
 *   3. 单遍遍历 ACPI MADT 中的全部 IOAPIC 条目，每发现一颗即映射 MMIO、读取实际引脚数、
 *      单次连续 kzalloc(头 + shadow_rtes[]) 并调用 platform_device_register()，
 *      由总线框架自动完成 match -> ioapic_plat_probe() -> 挂入 g_irqchip_class 闭环。
 */

/* =========================================================================
 * 1. 内部辅助：设备对象析构回调与极简实例命名
 * ========================================================================= */

/**
 * @brief 当 IOAPIC 设备原子引用计数归零时自动释放整块连续内存（头 + shadow_rtes[]）
 */
static void ioapic_device_release(device_t *dev) {
    platform_device_t *pdev   = CONTAINER_OF(dev, platform_device_t, dev);
    ioapic_device_t   *ioapic = CONTAINER_OF(pdev, ioapic_device_t, pdev);
    kfree(ioapic);
}

/**
 * @brief 生成可读实例名（如 "ioapic0", "ioapic1"，零 snprintf 依赖）
 */
static void ioapic_format_name(char8 *buf, uint32 idx) {
    const char8 *prefix = "ioapic";
    uint32 p = 0U;
    while (prefix[p] != '\0') {
        buf[p] = prefix[p];
        p++;
    }
    if (idx < 10U) {
        buf[p++] = (char8)('0' + idx);
    } else {
        buf[p++] = (char8)('0' + ((idx / 10U) % 10U));
        buf[p++] = (char8)('0' + (idx % 10U));
    }
    buf[p] = '\0';
}

/* =========================================================================
 * 2. IOAPIC 子系统初始化入口
 * ========================================================================= */

/**
 * @brief 初始化 IOAPIC 子系统（注册平台驱动 + 单遍扫描 MADT 注册全部 IOAPIC 平台设备）
 *
 * 前置依赖：acpi_init()、slub_init()、vmalloc_init()、device_core_init() 均已完成。
 */
void ioapic_init(void) {
    /* 1. 优先处理传统 8259A PIC 与 8254 PIT（内部自动核查 MADT PCAT_COMPAT 标志） */
    _8259A_8254_disable();

    /* 2. 先注册 ioapic_driver 到 platform_bus（随后每次注册设备都会立刻自动 match -> probe） */
    if (platform_driver_register(&ioapic_driver) != 0) {
        PR_ERROR("[IOAPIC] Failed to register ioapic_driver on platform_bus.\n");
        return;
    }

    /* 3. 单遍扫描 ACPI MADT 中所有 IOAPIC 条目，逐颗分配并注册为标准平台设备 */
    uint32 idx = 0U;

    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, MADT_TYPE_IOAPIC, ioapic_entry_t, e) {
        uint64 phys_addr = (uint64)e->ioapic_address;

        /* 3.1 建立 4 KB 非缓存 MMIO 映射（IOREGSEL/IOWIN/EOIR 均位于首 4 KB 页内） */
        ioapic_hw_res_t *hw_res = (ioapic_hw_res_t *)io_remap(phys_addr, 4096ULL);
        if (hw_res == NULL) {
            PR_ERROR("[IOAPIC] io_remap failed for IOAPIC id=%d pa=%#lx\n",
                     (int32)e->ioapic_id, phys_addr);
            continue;
        }

        /* 3.2 读取硬件版本寄存器 (0x01)：[7:0]=版本号，[23:16]=MRE（实际引脚总数 - 1） */
        hw_res->reg_sel = (uint32)IOAPIC_REG_VER;
        uint32 ver         = hw_res->reg_win;
        uint8  version     = (uint8)(ver & 0xFFU);
        uint16 max_entries = (uint16)(((ver >> 16) & 0xFFU) + 1U);

        /* 3.3 一次连续分配：ioapic_device_t 头部 + 尾部柔性数组 shadow_rtes[max_entries] */
        uint64 total_size = (uint64)sizeof(ioapic_device_t)
                          + ((uint64)max_entries * (uint64)sizeof(ioapic_rte_t));
        ioapic_device_t *dev = (ioapic_device_t *)kzalloc(total_size);
        if (dev == NULL) {
            PR_ERROR("PANIC: [IOAPIC] kzalloc failed for IOAPIC id=%d (%ld bytes)\n",
                     (int32)e->ioapic_id, (int64)total_size);
            while (1) asm_hlt();
        }

        /* 3.4 填充控制器静态元数据 */
        dev->phys_addr        = phys_addr;
        dev->hw_res           = hw_res;
        dev->lock             = 0U;
        dev->id               = e->ioapic_id;
        dev->version          = version;
        dev->max_intr_entries = max_entries;
        dev->gsi_base         = e->global_system_interrupt_base;

        /* 3.5 填充标准平台设备资源描述与兼容匹配标识（platform_device_register 会保留 release） */
        dev->res[0].type  = DEV_RES_MMIO;
        dev->res[0].flags = 0U;
        dev->res[0].start = phys_addr;
        dev->res[0].end   = phys_addr + 4095ULL;
        dev->res[0].name  = "ioapic-mmio";

        dev->pdev.compatible    = IOAPIC_COMPATIBLE_STR;
        dev->pdev.resources     = dev->res;
        dev->pdev.num_resources = 1U;
        dev->pdev.platform_data = NULL;
        dev->pdev.dev.release   = ioapic_device_release;

        char8 dev_name[DEVICE_NAME_MAX];
        ioapic_format_name(dev_name, idx);

        /* 3.6 注册至 platform_bus（父节点传 NULL 挂入 root），自动触发 ioapic_plat_probe() */
        if (platform_device_register(&dev->pdev, dev_name, NULL) != 0) {
            PR_ERROR("[IOAPIC] Failed to register platform device '%s'\n", dev_name);
            kfree(dev);
            continue;
        }

        idx++;
    }

    PR_OK("[IOAPIC] Registered %d IOAPIC platform device(s).\n", (int32)idx);
}