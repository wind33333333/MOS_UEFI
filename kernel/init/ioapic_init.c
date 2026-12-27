#include "../x64/acpi.h"
#include "printk.h"
#include "slub.h"
#include "vmalloc.h"
#include "../include/ioapic.h"


/* =========================================================================
 * 5. 资源分配与硬件配置解耦：开机探测分配 vs 零分配硬件重置 / S3 唤醒恢复
 * ========================================================================= */

/**
 * @brief 为单个 IOAPIC 分配内核软件与 MMIO 资源，并探测硬件版本/引脚数（仅开机执行一次）
 *
 * 职责严格限定为一次性资源准备：
 *   1) 通过 ioremap 建立 4 KB 非缓存 MMIO 映射；
 *   2) 读取 IOAPIC_REG_VER 确定 version 与 max_intr_entries；
 *   3) 按引脚数通过 kzalloc 分配内存镜像数组 shadow_rtes。
 *
 * @param dev 已填充 phys_addr / id / gsi_base 的 IOAPIC 描述符
 * @return boolean 资源就绪返回 TRUE，MMIO 映射失败返回 FALSE
 */
static inline boolean ioapic_alloc_device_res(ioapic_device_t *dev) {
    if (dev == NULL) {
        return FALSE;
    }

    /* 1. 映射 4 KB 非缓存 MMIO 寄存器页（全局常驻，唤醒后页表仍在，无需重复映射） */
    dev->hw_res = (ioapic_hw_res_t *)io_remap(dev->phys_addr, 4096ULL);
    if (dev->hw_res == NULL) {
        PR_ERROR("[IOAPIC] ioremap failed for IOAPIC id=%d pa=%#lx\n",
                 (int32)dev->id, dev->phys_addr);
        return FALSE;
    }

    /* 2. 读取版本寄存器 (0x01)：[7:0] 为硬件版本号，[23:16] 为 MRE（引脚总数 - 1） */
    uint64 irq_flags;
    spin_lock_irqsave(&dev->lock, &irq_flags);
    uint32 ver = ioapic_read_unlocked(dev, IOAPIC_REG_VER);
    spin_unlock_irqrestore(&dev->lock, irq_flags);

    dev->version          = (uint8)(ver & 0xFFU);
    dev->max_intr_entries = (uint16)(((ver >> 16) & 0xFFU) + 1U);

    /* 3. 分配清零的内存镜像 RTE 数组（用于运行期快速 Mask/Unmask 及 S3 唤醒回刷） */
    dev->shadow_rtes = (ioapic_rte_t *)kzalloc((uint64)dev->max_intr_entries * sizeof(ioapic_rte_t));
    if (dev->shadow_rtes == NULL) {
        PR_WARN("[IOAPIC] kzalloc shadow_rtes failed for id=%d, falling back to MMIO read.\n",
                (int32)dev->id);
    }

    return TRUE;
}


/* =========================================================================
 * 6. IOAPIC 子系统初始化入口（扫描 ACPI MADT 动态构建拓扑）
 * ========================================================================= */

/**
 * @brief 初始化 IOAPIC 子系统
 *
 * 执行流程（资源分配与硬件配置彻底分离）：
 *   1) 读取 ACPI MADT 主表，按 PCAT_COMPAT 标志安全重映射并禁用传统 8259A；
 *   2) Pass 1 统计 MADT 中的 IOAPIC 控制器总数与 ISA ISO 重定向条目总数；
 *   3) 通过 kzalloc 精确分配 ioapic_info.devices 与 ioapic_info.isos 数组；
 *   4) Pass 2a 采集 ISO 覆盖表；
 *   5) Pass 2b 填充各 IOAPIC 描述符：先调 ioapic_alloc_device_res() 映射 MMIO 并
 *      分配 shadow_rtes，再调 ioapic_reset_device() 执行纯硬件清零屏蔽。
 *
 * 前置依赖：acpi_init()、slub_init()、vmalloc_init() 均已完成。
 */
void ioapic_init(void) {
    /* 1. 优先处理传统 8259A（依赖 MADT 的 PCAT_COMPAT 标志位） */
    _8259A_8254_disable();

    /* 2. Pass 1：精确统计 MADT 中 IOAPIC 与 ISA ISO 条目数量 */
    uint32 ioapic_cnt = 0U;
    uint32 iso_cnt    = 0U;

    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, MADT_TYPE_IOAPIC, ioapic_entry_t, e) {
        (void)e;
        ioapic_cnt++;
    }

    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, MADT_TYPE_ISO, interrupt_source_override_entry_t, iso) {
        (void)iso;
        iso_cnt++;
    }

    if (ioapic_cnt == 0U) {
        PR_WARN("[IOAPIC] No IOAPIC entries found in ACPI MADT.\n");
        return;
    }

    /* 3. 动态分配全局 IOAPIC 设备数组与 ISO 覆盖数组 */
    ioapic_info.devices = (ioapic_device_t *)kzalloc((uint64)ioapic_cnt * sizeof(ioapic_device_t));
    if (ioapic_info.devices == NULL) {
        PR_ERROR("PANIC: [IOAPIC] kzalloc failed for %d ioapic_device_t entries\n",
                 (int32)ioapic_cnt);
        while (1) asm_hlt();
    }
    ioapic_info.ioapic_count = ioapic_cnt;

    if (iso_cnt > 0U) {
        ioapic_info.isos = (ioapic_iso_t *)kzalloc((uint64)iso_cnt * sizeof(ioapic_iso_t));
        if (ioapic_info.isos == NULL) {
            PR_WARN("[IOAPIC] kzalloc failed for %d ISO entries, ISA overrides unavailable.\n",
                    (int32)iso_cnt);
        } else {
            ioapic_info.iso_count = iso_cnt;
        }
    }

    /* 4. Pass 2a：采集 MADT ISA Interrupt Source Override 覆盖记录 */
    if (ioapic_info.isos != NULL) {
        uint32 idx = 0U;
        ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, MADT_TYPE_ISO, interrupt_source_override_entry_t, iso) {
            if (idx >= ioapic_info.iso_count) {
                break;
            }
            ioapic_info.isos[idx].irq_source = iso->irq_source;
            ioapic_info.isos[idx].gsi        = iso->global_system_interrupt;
            ioapic_info.isos[idx].flags      = iso->flags;

            PR_INFO("[IOAPIC] ISO: ISA IRQ %d -> GSI %d (flags=%#x)\n",
                    (int32)iso->irq_source,
                    (int32)iso->global_system_interrupt,
                    (int32)iso->flags);
            idx++;
        }
    }

    /* 5. Pass 2b：先一次性分配软件/MMIO 资源，再执行纯硬件全引脚屏蔽重置 */
    uint32 dev_idx    = 0U;
    uint32 active_cnt = 0U;

    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, MADT_TYPE_IOAPIC, ioapic_entry_t, e) {
        if (dev_idx >= ioapic_info.ioapic_count) {
            break;
        }
        ioapic_device_t *dev = &ioapic_info.devices[dev_idx];
        dev->id        = e->ioapic_id;
        dev->phys_addr = (uint64)e->ioapic_address;
        dev->gsi_base  = e->global_system_interrupt_base;
        dev->lock      = 0U;

        if (ioapic_alloc_device_res(dev) == TRUE) {
            ioapic_reset_device(dev);
            active_cnt++;
        }
        dev_idx++;
    }

    PR_OK("[IOAPIC] Initialized %d/%d IOAPIC controller(s), %d ISA ISO override(s).\n",
          (int32)active_cnt, (int32)ioapic_info.ioapic_count, (int32)ioapic_info.iso_count);
}