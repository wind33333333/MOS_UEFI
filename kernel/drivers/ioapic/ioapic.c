#include "ioapic.h"
#include "../x64/acpi.h"
#include "printk.h"
#include "slub.h"
#include "vmalloc.h"

/**
 * @file ioapic.c
 * @brief x86-64 I/O APIC 硬件控制与标准 platform_driver 实现（2 层继承 + driver_data 组合）
 *
 * 职责：
 *   1. 安全重映射并屏蔽传统双 8259A PIC 及 8254 PIT；
 *   2. 提供 SMP + IRQ 并发安全的 64 位 RTE 读写、单引脚 Mask/Unmask 与定向 EOI；
 *   3. 经 g_irqchip_class 功能类链表 + dev_get_drvdata() 动态反查任意全局 GSI 归属控制器；
 *   4. 实现标准 platform_driver_t：
 *      - probe()    ：读取平台资源与 platform_data -> io_remap -> 探测引脚数 -> kzalloc 私有
 *                     ioapic_device_t（含 shadow_rtes[]）-> platform_set_drvdata() -> 重置并入类；
 *      - remove()   ：屏蔽全部引脚并 kfree 释放驱动私有对象（底层 platform_device_t 完好无损）；
 *      - shutdown() ：关机前仅静默硬件引脚，不释放内存。
 */

/* 引用 device_core_init.c 中注册的中断控制器功能类 */
extern device_class_t g_irqchip_class;

/* MADT 主表标志位 Bit 0：为 1 表示主板存在传统双 8259A PIC，必须先重映射再屏蔽 */
#define MADT_FLAG_PCAT_COMPAT 0x01U

/* =========================================================================
 * 1. 传统 8259A PIC 与 8254 PIT 安全禁用
 * ========================================================================= */

/**
 * @brief 按 MADT PCAT_COMPAT 标志安全重映射并屏蔽传统双 8259A，同时静默 8254 PIT
 *
 * 为什么要先 ICW1~ICW4 重映射再写 0xFF 屏蔽？
 *   - 上电默认 8259A 主片中断向量落在 0x08..0x0F，与 x86-64 CPU 异常（如 #DF=0x08）冲突；
 *   - 即使随后写入 0xFF 屏蔽，在途的 Spurious IRQ7 仍可能触发 0x0F 伪异常；
 *   - 先将其重映射至 0x20/0x28 远离异常区并清空内部状态，再全屏蔽，可彻底消除隐患。
 */
void _8259A_8254_disable(void) {
    const madt_t *madt = (const madt_t *)acpi_get_table(ACPI_SIG_APIC, 0U);

    if (madt == NULL || (madt->flags & MADT_FLAG_PCAT_COMPAT) == 0U) {
        PR_INFO("[IOAPIC] MADT PCAT_COMPAT=0, skipping legacy 8259A disable.\n");
        return;
    }

    /* 1. ICW1：启动级联初始化序列，并声明需要 ICW4 */
    asm_io_out8(0x20, 0x11);
    asm_io_out8(0xA0, 0x11);

    /* 2. ICW2：将主片重映射至 0x20，从片重映射至 0x28（彻底避开 0x00..0x1F 异常向量） */
    asm_io_out8(0x21, 0x20);
    asm_io_out8(0xA1, 0x28);

    /* 3. ICW3：主片 IRQ2 接从片（0x04），从片级联标识号为 2（0x02） */
    asm_io_out8(0x21, 0x04);
    asm_io_out8(0xA1, 0x02);

    /* 4. ICW4：设为 8086/88 模式 */
    asm_io_out8(0x21, 0x01);
    asm_io_out8(0xA1, 0x01);

    /* 5. OCW1：写入全 1 屏蔽字，彻底关闭主/从 8259A 全部 16 路传统中断 */
    asm_io_out8(0x21, 0xFF);
    asm_io_out8(0xA1, 0xFF);

    /* 6. 静默传统 8254 PIT 三个计数器通道（置为单次模式并清零计数值） */
    asm_io_out8(0x43, 0x30); asm_io_out8(0x40, 0x00); asm_io_out8(0x40, 0x00);
    asm_io_out8(0x43, 0x70); asm_io_out8(0x41, 0x00); asm_io_out8(0x41, 0x00);
    asm_io_out8(0x43, 0xB0); asm_io_out8(0x42, 0x00); asm_io_out8(0x42, 0x00);

    PR_INFO("[IOAPIC] Legacy dual-8259A remapped (0x20/0x28) & masked, 8254 PIT silenced.\n");
}

/* =========================================================================
 * 2. RTE 并发安全读写、单引脚屏蔽/解屏蔽与定向 EOI 接口
 * ========================================================================= */

/**
 * @brief 内部无锁辅助：经尾部柔性数组 shadow_rtes[] 单次 MMIO 写切换引脚 Mask 位
 *
 * 优势：由于 shadow_rtes[] 始终与硬件低 32 位保持同步，只需在内存中改写 Mask 位
 *       并单次写回 IOWIN，省去一次缓慢的非缓存 MMIO 读取往返。
 * 前提：调用方必须已持有 dev->lock 且已校验 dev / hw_res / pin 合法性。
 */
static inline void ioapic_set_pin_mask_unlocked(ioapic_device_t *dev, uint8 pin, uint8 masked) {
    uint8 low_idx = (uint8)(IOAPIC_REG_REDTBL_BASE + ((uint32)pin * 2U));

    IOAPIC_RTE_SET_MASK(dev->shadow_rtes[pin], masked);
    ioapic_write_unlocked(dev, low_idx, IOAPIC_RTE_LOW(dev->shadow_rtes[pin]));
}

/**
 * @brief 并发安全读取指定 IOAPIC 引脚的当前 64 位硬件 RTE（含实时 Delivery Status / Remote IRR）
 */
ioapic_rte_t ioapic_read_rte(ioapic_device_t *dev, uint8 pin) {
    if (dev == NULL || dev->hw_res == NULL || (uint16)pin >= dev->max_intr_entries) {
        PR_ERROR("[IOAPIC] read_rte invalid args (dev=%#lx, pin=%d)\n",
                 (uint64)dev, (int32)pin);
        return IOAPIC_RTE_ENCODE_MASK(IOAPIC_MASKED);
    }

    uint8  low_idx  = (uint8)(IOAPIC_REG_REDTBL_BASE + ((uint32)pin * 2U));
    uint8  high_idx = (uint8)(low_idx + 1U);
    uint64 irq_flags;

    /* 关中断加锁：防止多核或中断嵌套冲掉 IOREGSEL 索引寄存器 */
    spin_lock_irqsave(&dev->lock, &irq_flags);
    uint32 low  = ioapic_read_unlocked(dev, low_idx);
    uint32 high = ioapic_read_unlocked(dev, high_idx);
    spin_unlock_irqrestore(&dev->lock, irq_flags);

    return IOAPIC_RTE_FROM_DWORDS(low, high);
}

/**
 * @brief 原子安全写入指定 IOAPIC 引脚的 64 位 RTE（严格防幽灵中断三步写序）
 *
 * 写序原理解释：
 *   IOAPIC 一次只能写 32 位，若直接先写低 32 位（带 Mask=0）再写高 32 位，
 *   两次写之间若恰好触发外设中断，硬件会用“新向量 + 旧目标 CPU”发出幽灵中断。
 *   因此必须：1) 先写带 Mask=1 的低 32 位；2) 再写高 32 位；3) 如需解屏蔽则补写最终低 32 位。
 */
void ioapic_write_rte(ioapic_device_t *dev, uint8 pin, ioapic_rte_t rte) {
    if (dev == NULL || dev->hw_res == NULL || (uint16)pin >= dev->max_intr_entries) {
        PR_ERROR("[IOAPIC] write_rte invalid args (dev=%#lx, pin=%d, max=%d)\n",
                 (uint64)dev, (int32)pin,
                 (dev != NULL) ? (int32)dev->max_intr_entries : 0);
        return;
    }

    uint8  low_idx    = (uint8)(IOAPIC_REG_REDTBL_BASE + ((uint32)pin * 2U));
    uint8  high_idx   = (uint8)(low_idx + 1U);
    uint32 final_low  = IOAPIC_RTE_LOW(rte);
    uint32 final_high = IOAPIC_RTE_HIGH(rte);
    uint32 masked_low = final_low | (uint32)IOAPIC_RTE_MASK_BIT;
    uint64 irq_flags;

    spin_lock_irqsave(&dev->lock, &irq_flags);

    /* 1. 先屏蔽低 32 位，阻断配置窗口内的在途中断 */
    ioapic_write_unlocked(dev, low_idx, masked_low);

    /* 2. 写入高 32 位（目标 Local APIC ID / 逻辑目标掩码） */
    ioapic_write_unlocked(dev, high_idx, final_high);

    /* 3. 若调用方期望放行中断（Mask=0），最后补写正式低 32 位生效 */
    if (IOAPIC_RTE_GET_MASK(rte) == IOAPIC_UNMASKED) {
        ioapic_write_unlocked(dev, low_idx, final_low);
    }

    /* 4. 同步刷新尾部柔性数组镜像 RTE，供 Mask 加速与 S3 唤醒回刷 */
    dev->shadow_rtes[pin] = rte;

    spin_unlock_irqrestore(&dev->lock, irq_flags);
}

/**
 * @brief 内部公共辅助：加锁切换单引脚屏蔽状态
 */
static void ioapic_set_pin_mask(ioapic_device_t *dev, uint8 pin, uint8 masked) {
    if (dev == NULL || dev->hw_res == NULL || (uint16)pin >= dev->max_intr_entries) {
        return;
    }

    uint64 irq_flags;
    spin_lock_irqsave(&dev->lock, &irq_flags);
    ioapic_set_pin_mask_unlocked(dev, pin, masked);
    spin_unlock_irqrestore(&dev->lock, irq_flags);
}

void ioapic_mask_pin(ioapic_device_t *dev, uint8 pin) {
    ioapic_set_pin_mask(dev, pin, IOAPIC_MASKED);
}

void ioapic_unmask_pin(ioapic_device_t *dev, uint8 pin) {
    ioapic_set_pin_mask(dev, pin, IOAPIC_UNMASKED);
}

/**
 * @brief 向支持定向 EOI（硬件版本 >= 0x20）的 IOAPIC 发送定向 EOI
 *
 * 偏移 0x40 的 EOIR 为独立 MMIO 寄存器，不经过 IOREGSEL，可直接原子写入。
 */
void ioapic_eoi(ioapic_device_t *dev, uint8 vector) {
    if (dev == NULL || dev->hw_res == NULL) {
        return;
    }
    if (dev->version >= IOAPIC_VER_EOI_MIN) {
        dev->hw_res->reg_eoi = (uint32)vector;
    }
}

/* =========================================================================
 * 3. 全局 GSI 寻址（直扫 g_irqchip_class 功能类链表 + dev_get_drvdata）
 * ========================================================================= */

typedef struct {
    uint32           gsi;     /* 待查找的全局系统中断号 */
    uint8           *out_pin; /* 输出参数：对应的局部引脚号 */
    ioapic_device_t *matched; /* 命中的 IOAPIC 驱动私有上下文指针 */
} ioapic_gsi_query_t;

/**
 * @brief device_class_for_each 回调函数：判断当前 irqchip 设备是否覆盖目标 GSI 区间
 */
static int32 ioapic_match_gsi_cb(device_t *dev, void *ctx) {
    ioapic_gsi_query_t *q = (ioapic_gsi_query_t *)ctx;

    /* 过滤同一功能类下可能挂载的非 IOAPIC 中断控制器 */
    if (dev->driver != &ioapic_driver.drv) {
        return 0;
    }

    /* 直接经基类 dev_get_drvdata 取回驱动私有上下文，无需知道具体总线结构 */
    ioapic_device_t *ioapic = (ioapic_device_t *)dev_get_drvdata(dev);
    if (ioapic == NULL || ioapic->hw_res == NULL || ioapic->max_intr_entries == 0U) {
        return 0;
    }

    /* 检查 GSI 是否落在本芯片负责的 [gsi_base, gsi_base + max_intr_entries - 1] 区间内 */
    if (q->gsi >= ioapic->gsi_base &&
        q->gsi < ioapic->gsi_base + (uint32)ioapic->max_intr_entries) {
        if (q->out_pin != NULL) {
            *q->out_pin = (uint8)(q->gsi - ioapic->gsi_base);
        }
        q->matched = ioapic;
        return 1; /* 返回非 0 立即中止遍历 */
    }

    return 0;
}

/**
 * @brief 按全局系统中断号（GSI）反查归属 IOAPIC 控制器与局部引脚号
 */
ioapic_device_t *ioapic_find_by_gsi(uint32 gsi, uint8 *out_pin) {
    ioapic_gsi_query_t query = {
        .gsi     = gsi,
        .out_pin = out_pin,
        .matched = NULL
    };

    (void)device_class_for_each(&g_irqchip_class, ioapic_match_gsi_cb, &query);
    return query.matched;
}

/**
 * @brief 按需直查 ACPI MADT ISO，解析传统 ISA IRQ（如 ACPI SCI）对应的最终 GSI 与电气属性
 *
 * 严格遵循 ACPI Pull 模式：不分配常驻 ISO 缓存数组，需要时通过 O(1) 缓存的
 * ACPI_FOR_EACH_SUBTABLE 实时扫描 MADT_TYPE_ISO；未命中时回退 ISA 默认（恒等、高有效、边沿）。
 */
uint32 ioapic_isa_irq_to_gsi(uint8 isa_irq, uint8 *out_polarity, uint8 *out_trigger_mode) {
    uint32 gsi      = (uint32)isa_irq;
    uint8  polarity = IOAPIC_POLARITY_HIGH;
    uint8  trigger  = IOAPIC_TRIGGER_EDGE;

    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, MADT_TYPE_ISO, interrupt_source_override_entry_t, iso) {
        if (iso->irq_source != isa_irq) {
            continue;
        }

        gsi = iso->global_system_interrupt;

        /* 解码极性标志 Bit [1:0]（00=遵循总线默认, 01=高电平有效, 11=低电平有效） */
        uint16 pol_bits = (uint16)(iso->flags & MADT_INTI_POLARITY_MASK);
        if (pol_bits == MADT_INTI_POLARITY_LOW) {
            polarity = IOAPIC_POLARITY_LOW;
        } else if (pol_bits == MADT_INTI_POLARITY_HIGH) {
            polarity = IOAPIC_POLARITY_HIGH;
        }

        /* 解码触发方式标志 Bit [3:2]（00=遵循总线默认, 01=边沿触发, 11=电平触发） */
        uint16 trg_bits = (uint16)(iso->flags & MADT_INTI_TRIGGER_MASK);
        if (trg_bits == MADT_INTI_TRIGGER_LEVEL) {
            trigger = IOAPIC_TRIGGER_LEVEL;
        } else if (trg_bits == MADT_INTI_TRIGGER_EDGE) {
            trigger = IOAPIC_TRIGGER_EDGE;
        }
        break;
    }

    if (out_polarity != NULL) {
        *out_polarity = polarity;
    }
    if (out_trigger_mode != NULL) {
        *out_trigger_mode = trigger;
    }
    return gsi;
}

void ioapic_mask_gsi(uint32 gsi) {
    uint8 pin = 0U;
    ioapic_device_t *dev = ioapic_find_by_gsi(gsi, &pin);
    if (dev != NULL) {
        ioapic_mask_pin(dev, pin);
    }
}

void ioapic_unmask_gsi(uint32 gsi) {
    uint8 pin = 0U;
    ioapic_device_t *dev = ioapic_find_by_gsi(gsi, &pin);
    if (dev != NULL) {
        ioapic_unmask_pin(dev, pin);
    }
}

int32 ioapic_route_gsi(uint32 gsi, ioapic_rte_t rte) {
    uint8 pin = 0U;
    ioapic_device_t *dev = ioapic_find_by_gsi(gsi, &pin);
    if (dev == NULL) {
        PR_ERROR("[IOAPIC] route_gsi: no controller owns GSI %d\n", (int32)gsi);
        return -1;
    }
    ioapic_write_rte(dev, pin, rte);
    return 0;
}

/* =========================================================================
 * 4. 纯硬件重置与 S3 深度休眠唤醒恢复（零动态分配，可重复调用）
 * ========================================================================= */

/**
 * @brief 纯硬件重置单个 IOAPIC：将全部引脚置为 Mask=1、Vector=0x20 的安全初始态
 *
 * 注：Vector 设为 0x20（合法外部中断下界）而非 0x00，防止部分缺陷芯片在极端毛刺下误发 #DE 异常。
 */
void ioapic_reset_device(ioapic_device_t *dev) {
    if (dev == NULL || dev->hw_res == NULL || dev->max_intr_entries == 0U) {
        return;
    }

    ioapic_rte_t safe_rte = IOAPIC_RTE_MAKE(
        0x20U,
        IOAPIC_DELIV_FIXED,
        IOAPIC_DEST_PHYSICAL,
        IOAPIC_POLARITY_HIGH,
        IOAPIC_TRIGGER_EDGE,
        IOAPIC_MASKED,
        0U
    );

    for (uint16 pin = 0U; pin < dev->max_intr_entries; pin++) {
        ioapic_write_rte(dev, (uint8)pin, safe_rte);
    }

    PR_INFO("[IOAPIC] id=%d ver=%#x pins=%d gsi=[%d..%d] pa=%#lx va=%#lx (all masked)\n",
            (int32)dev->id,
            (int32)dev->version,
            (int32)dev->max_intr_entries,
            (int32)dev->gsi_base,
            (int32)(dev->gsi_base + (uint32)dev->max_intr_entries - 1U),
            dev->phys_addr,
            (uint64)dev->hw_res);
}

/**
 * @brief S3 唤醒恢复单个 IOAPIC：将常驻内存的 shadow_rtes[] 全量回刷至复位后的硬件寄存器
 */
void ioapic_resume_device(ioapic_device_t *dev) {
    if (dev == NULL || dev->hw_res == NULL || dev->max_intr_entries == 0U) {
        return;
    }

    for (uint16 pin = 0U; pin < dev->max_intr_entries; pin++) {
        ioapic_write_rte(dev, (uint8)pin, dev->shadow_rtes[pin]);
    }
}

static int32 ioapic_resume_cb(device_t *dev, void *ctx) {
    (void)ctx;
    if (dev->driver == &ioapic_driver.drv) {
        ioapic_resume_device((ioapic_device_t *)dev_get_drvdata(dev));
    }
    return 0;
}

/**
 * @brief S3 全局唤醒恢复兼容入口（独立调用时重新屏蔽 8259A 并恢复全部 IOAPIC）
 */
void ioapic_resume(void) {
    _8259A_8254_disable();
    (void)device_class_for_each(&g_irqchip_class, ioapic_resume_cb, NULL);
}

/* =========================================================================
 * 5. 标准 Platform 驱动生命周期回调（2 层继承 + driver_data 组合）
 * ========================================================================= */

/** 平台总线兼容性匹配表（以 NULL 结尾） */
static const char8 *const g_ioapic_match_table[] = {
    IOAPIC_COMPATIBLE_STR,
    NULL
};

/**
 * @brief Platform 驱动 probe 回调：映射 MMIO、探测引脚数、分配驱动私有对象并绑定 driver_data
 *
 * 相比旧版 3 层继承的核心改进：
 *   - 仅做一次 to_platform_device(dev)（第 1 层 -> 第 2 层）；
 *   - 所有硬件探测（io_remap / 读 VER 寄存器）和私有内存分配（ioapic_device_t + shadow_rtes[]）
 *     全部收拢在驱动 probe 内部，枚举层（ioapic_init.c）零耦合。
 */
static int32 ioapic_plat_probe(device_t *dev) {
    platform_device_t        *pdev  = to_platform_device(dev);
    const dev_resource_t     *mmio  = platform_get_resource(pdev, DEV_RES_MMIO, 0U);
    const ioapic_plat_data_t *pdata = (const ioapic_plat_data_t *)platform_get_platdata(pdev);

    if (mmio == NULL || pdata == NULL || mmio->start == 0ULL) {
        PR_ERROR("[IOAPIC] probe failed: missing MMIO resource or platform_data on '%s'\n",
                 dev->name);
        return -1;
    }

    /* 1. 建立 4 KB 非缓存 MMIO 映射（IOREGSEL / IOWIN / EOIR 均位于首 4 KB 页内） */
    uint64           map_size = (mmio->end >= mmio->start) ? (mmio->end - mmio->start + 1ULL) : 4096ULL;
    ioapic_hw_res_t *hw_res   = (ioapic_hw_res_t *)io_remap(mmio->start, map_size);
    if (hw_res == NULL) {
        PR_ERROR("[IOAPIC] probe failed: io_remap failed for '%s' pa=%#lx\n",
                 dev->name, mmio->start);
        return -1;
    }

    /* 2. 读取硬件版本寄存器 (0x01)：[7:0]=版本号，[23:16]=MRE（实际引脚总数 - 1） */
    hw_res->reg_sel    = (uint32)IOAPIC_REG_VER;
    uint32 ver         = hw_res->reg_win;
    uint8  version     = (uint8)(ver & 0xFFU);
    uint16 max_entries = (uint16)(((ver >> 16) & 0xFFU) + 1U);

    /* 3. 单次连续分配纯驱动私有结构体：ioapic_device_t 头部 + shadow_rtes[max_entries] */
    uint64 total_size = (uint64)sizeof(ioapic_device_t)
                      + ((uint64)max_entries * (uint64)sizeof(ioapic_rte_t));
    ioapic_device_t *ioapic = (ioapic_device_t *)kzalloc(total_size);
    if (ioapic == NULL) {
        PR_ERROR("[IOAPIC] probe failed: kzalloc(%ld bytes) OOM on '%s'\n",
                 (int64)total_size, dev->name);
        /* TODO(vmalloc): 若 vmalloc 提供 io_unmap/vunmap，在此回收 hw_res 虚拟映射防泄漏 */
        return -1;
    }

    /* 4. 填充驱动私有运行时状态，并建立反向指针与 driver_data 组合绑定 */
    ioapic->pdev             = pdev;
    ioapic->phys_addr        = mmio->start;
    ioapic->hw_res           = hw_res;
    ioapic->lock             = 0U;
    ioapic->id               = pdata->id;
    ioapic->version          = version;
    ioapic->max_intr_entries = max_entries;
    ioapic->gsi_base         = pdata->gsi_base;

    platform_set_drvdata(pdev, ioapic);

    /* 5. 纯硬件全引脚安全屏蔽重置 */
    ioapic_reset_device(ioapic);

    /* 6. 挂入跨总线中断控制器功能类 g_irqchip_class，供全局 GSI 路由查找与 DAG 依赖引用 */
    (void)device_attach_class(dev, &g_irqchip_class);
    return 0;
}

/**
 * @brief Platform 驱动 remove 回调：屏蔽所有硬件引脚并释放 driver_data 私有对象
 *
 * 注意：底层 platform_device_t 由 device_core 引用计数独立管理，此处只释放驱动私有内存。
 */
static void ioapic_plat_remove(device_t *dev) {
    ioapic_device_t *ioapic = (ioapic_device_t *)dev_get_drvdata(dev);
    if (ioapic == NULL) {
        return;
    }
    for (uint16 pin = 0U; pin < ioapic->max_intr_entries; pin++) {
        ioapic_mask_pin(ioapic, (uint8)pin);
    }
    /* TODO(vmalloc): 若 vmalloc 提供 io_unmap/vunmap，在此释放 ioapic->hw_res 映射 */
    dev_set_drvdata(dev, NULL);
    kfree(ioapic);
}

/**
 * @brief Platform 驱动 shutdown 回调：关机/重启前仅静默全部硬件引脚（不释放内存）
 */
static void ioapic_plat_shutdown(device_t *dev) {
    ioapic_device_t *ioapic = (ioapic_device_t *)dev_get_drvdata(dev);
    if (ioapic == NULL) {
        return;
    }
    for (uint16 pin = 0U; pin < ioapic->max_intr_entries; pin++) {
        ioapic_mask_pin(ioapic, (uint8)pin);
    }
}

/**
 * @brief Platform 驱动 suspend 回调（shadow_rtes[] 始终与硬件一致，无需额外保存动作）
 */
static int32 ioapic_plat_suspend(device_t *dev) {
    (void)dev;
    return 0;
}

/**
 * @brief Platform 驱动 resume 回调（由 device_resume_all() 按 DAG 拓扑正序最早唤醒调用）
 */
static int32 ioapic_plat_resume(device_t *dev) {
    ioapic_device_t *ioapic = (ioapic_device_t *)dev_get_drvdata(dev);
    if (ioapic == NULL) {
        return -1;
    }
    ioapic_resume_device(ioapic);
    return 0;
}

/** 全局 IOAPIC 平台驱动描述符 */
platform_driver_t ioapic_driver = {
    .drv = {
        .name     = "ioapic",
        .bus      = &platform_bus,
        .probe    = ioapic_plat_probe,
        .remove   = ioapic_plat_remove,
        .suspend  = ioapic_plat_suspend,
        .resume   = ioapic_plat_resume,
        .shutdown = ioapic_plat_shutdown
    },
    .match_table = g_ioapic_match_table
};