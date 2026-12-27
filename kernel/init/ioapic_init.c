#include "../x64/acpi.h"
#include "printk.h"
#include "slub.h"
#include "vmalloc.h"
#include "../include/ioapic.h"

/* =========================================================================
 * 1. 单个 IOAPIC 一次性探测与柔性数组连续分配
 * ========================================================================= */

/**
 * @brief 探测单个 IOAPIC 硬件引脚数，一次连续分配设备头与 shadow_rtes[] 柔性数组
 *
 * 执行步骤（与纯硬件重置彻底解耦，仅在系统启动期执行一次）：
 *   1) 通过 io_remap 建立 4 KB 非缓存 MMIO 映射（全局常驻，S3 唤醒后页表仍在）；
 *   2) 读取 IOAPIC_REG_VER 获取硬件版本与 max_intr_entries（每颗芯片引脚数可不同）；
 *   3) 按 sizeof(ioapic_device_t) + max_intr_entries * sizeof(ioapic_rte_t) 一次连续
 *      kzalloc 分配设备描述符与尾部 shadow_rtes[]，并填充控制器静态元数据。
 *
 * @param entry ACPI MADT 中的 IOAPIC 子表条目
 * @return ioapic_device_t* 分配就绪的设备指针；MMIO 映射失败返回 NULL
 */
static ioapic_device_t *ioapic_alloc_device_res(const ioapic_entry_t *entry) {
    if (entry == NULL) {
        return NULL;
    }

    uint64 phys_addr = (uint64)entry->ioapic_address;

    /* 1. 映射 4 KB 非缓存 MMIO 寄存器页（IOREGSEL / IOWIN / EOIR 均位于首 4 KB 内） */
    ioapic_hw_res_t *hw_res = (ioapic_hw_res_t *)io_remap(phys_addr, 4096ULL);
    if (hw_res == NULL) {
        PR_ERROR("[IOAPIC] io_remap failed for IOAPIC id=%d pa=%#lx\n",
                 (int32)entry->ioapic_id, phys_addr);
        return NULL;
    }

    /* 2. 读取版本寄存器 (0x01)：[7:0] 为硬件版本号，[23:16] 为 MRE（引脚总数 - 1） */
    hw_res->reg_sel = (uint32)IOAPIC_REG_VER;
    uint32 ver      = hw_res->reg_win;

    uint8  version     = (uint8)(ver & 0xFFU);
    uint16 max_entries = (uint16)(((ver >> 16) & 0xFFU) + 1U);

    /* 3. 单次连续分配 ioapic_device_t 头部 + 尾部柔性数组 shadow_rtes[max_entries] */
    uint64 total_size = (uint64)sizeof(ioapic_device_t)
                      + ((uint64)max_entries * (uint64)sizeof(ioapic_rte_t));
    ioapic_device_t *dev = (ioapic_device_t *)kzalloc(total_size);
    if (dev == NULL) {
        PR_ERROR("PANIC: [IOAPIC] kzalloc failed for IOAPIC id=%d (%ld bytes, pins=%d)\n",
                 (int32)entry->ioapic_id, (int64)total_size, (int32)max_entries);
        while (1) asm_hlt();
    }

    /* 4. 填充控制器元数据（shadow_rtes[] 初始内容已由 kzalloc 清零，随后由 reset 刷入安全态） */
    dev->phys_addr        = phys_addr;
    dev->hw_res           = hw_res;
    dev->lock             = 0U;
    dev->id               = entry->ioapic_id;
    dev->version          = version;
    dev->max_intr_entries = max_entries;
    dev->gsi_base         = entry->global_system_interrupt_base;

    return dev;
}

/* =========================================================================
 * 2. IOAPIC 子系统初始化入口（扫描 ACPI MADT 动态构建拓扑）
 * ========================================================================= */

/**
 * @brief 初始化 IOAPIC 子系统
 *
 * 执行流程（极简芯片拓扑 + 柔性数组单次分配 + 硬件配置解耦）：
 *   1) 按 MADT PCAT_COMPAT 标志安全重映射并禁用传统双 8259A 与 8254 PIT；
 *   2) Pass 1 统计 MADT 中的 IOAPIC 控制器总数；
 *   3) 通过 kzalloc 分配 ioapic_info.devices 指针数组；
 *   4) Pass 2 逐颗调用 ioapic_alloc_device_res() 完成 MMIO 映射与柔性数组连续分配，
 *      再调用 ioapic_reset_device() 执行纯硬件全引脚安全屏蔽重置。
 *
 * 注：MADT ISO 条目不再常驻缓存，需要时由 ioapic_isa_irq_to_gsi() 直接按需 Pull 查询。
 * 前置依赖：acpi_init()、slub_init()、vmalloc_init() 均已完成。
 */
void ioapic_init(void) {
    /* 1. 优先处理传统 8259A 与 8254 PIT（内部自行查询 MADT 的 PCAT_COMPAT 标志位） */
    _8259A_8254_disable();

    /* 2. Pass 1：精确统计 MADT 中 IOAPIC 控制器数量 */
    uint32 ioapic_cnt = 0U;
    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, MADT_TYPE_IOAPIC, ioapic_entry_t, e) {
        (void)e;
        ioapic_cnt++;
    }

    if (ioapic_cnt == 0U) {
        PR_WARN("[IOAPIC] No IOAPIC entries found in ACPI MADT.\n");
        return;
    }

    /* 3. 动态分配全局 IOAPIC 设备指针数组 */
    ioapic_info.devices = (ioapic_device_t **)kzalloc((uint64)ioapic_cnt * sizeof(ioapic_device_t *));
    if (ioapic_info.devices == NULL) {
        PR_ERROR("PANIC: [IOAPIC] kzalloc failed for %d ioapic_device_t* slots\n",
                 (int32)ioapic_cnt);
        while (1) asm_hlt();
    }
    ioapic_info.ioapic_count = ioapic_cnt;

    /* 4. Pass 2：逐颗探测引脚数、单次连续分配柔性数组并执行纯硬件全引脚屏蔽重置 */
    uint32 dev_idx    = 0U;
    uint32 active_cnt = 0U;

    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, MADT_TYPE_IOAPIC, ioapic_entry_t, e) {
        if (dev_idx >= ioapic_info.ioapic_count) {
            break;
        }

        ioapic_device_t *dev = ioapic_alloc_device_res(e);
        ioapic_info.devices[dev_idx] = dev;
        if (dev != NULL) {
            ioapic_reset_device(dev);
            active_cnt++;
        }
        dev_idx++;
    }

    PR_OK("[IOAPIC] Initialized %d/%d IOAPIC controller(s).\n",
          (int32)active_cnt, (int32)ioapic_info.ioapic_count);
}