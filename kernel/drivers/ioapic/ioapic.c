#include "ioapic.h"
#include "../x64/acpi.h"
#include "printk.h"

/* 全局 IOAPIC 拓扑信息实例（仅保留 devices 指针数组与 ioapic_count） */
ioapic_info_t ioapic_info = {0};

/* MADT 主表标志位：Bit 0 为 1 表示主板存在传统双 8259A PIC */
#define MADT_FLAG_PCAT_COMPAT 0x01U

/* =========================================================================
 * 1. 传统 8259A PIC 与 8254 PIT 安全禁用
 * ========================================================================= */

/**
 * @brief 禁用传统双 8259A 中断控制器与 8254 PIT 定时器
 *
 * 加固策略：
 *   1) 仅当 ACPI MADT 声明 PCAT_COMPAT (flags & 0x01) 时才访问 8259A 端口，
 *      避免在无 8259A 的现代纯 UEFI 主板或精简硬件虚拟机上踩空；
 *   2) 屏蔽前先执行标准 ICW1~ICW4 初始化序列，将主/从 8259A 向量基址重映射到
 *      0x20 / 0x28（远离 x86-64 0x00..0x1F CPU 异常区），同时清空芯片挂起状态，
 *      再写入 0xFF 全屏蔽，彻底杜绝开中断瞬间在途 Spurious IRQ7 冒充异常 0x0F。
 */
void _8259A_8254_disable(void) {
    const madt_t *madt = (const madt_t *)acpi_get_table(ACPI_SIG_APIC, 0U);

    if (madt == NULL || (madt->flags & MADT_FLAG_PCAT_COMPAT) == 0U) {
        PR_INFO("[IOAPIC] MADT PCAT_COMPAT=0, skipping legacy 8259A disable.\n");
        return;
    }

    /* 1. ICW1：启动级联初始化序列，声明后续将发送 ICW4 */
    asm_io_out8(0x20, 0x11);
    asm_io_out8(0xA0, 0x11);

    /* 2. ICW2：重映射主片向量基址至 0x20，从片至 0x28（避开 0x00..0x1F CPU 异常向量） */
    asm_io_out8(0x21, 0x20);
    asm_io_out8(0xA1, 0x28);

    /* 3. ICW3：主片 IRQ2 连接从片（0x04），从片级联标识为 2（0x02） */
    asm_io_out8(0x21, 0x04);
    asm_io_out8(0xA1, 0x02);

    /* 4. ICW4：设为 8086/88 模式 */
    asm_io_out8(0x21, 0x01);
    asm_io_out8(0xA1, 0x01);

    /* 5. OCW1：写入全 1 屏蔽字，彻底关闭主/从 8259A 全部 16 路传统 IRQ */
    asm_io_out8(0x21, 0xFF);
    asm_io_out8(0xA1, 0xFF);

    /* 6. 顺手静默传统 8254 PIT 三个计数器通道，避免旧固件遗留周期脉冲 */
    asm_io_out8(0x43, 0x30); /* 通道 0：单次中断模式，清零计数值 */
    asm_io_out8(0x40, 0x00);
    asm_io_out8(0x40, 0x00);

    asm_io_out8(0x43, 0x70); /* 通道 1 */
    asm_io_out8(0x41, 0x00);
    asm_io_out8(0x41, 0x00);

    asm_io_out8(0x43, 0xB0); /* 通道 2 */
    asm_io_out8(0x42, 0x00);
    asm_io_out8(0x42, 0x00);

    PR_INFO("[IOAPIC] Legacy dual-8259A remapped (0x20/0x28) & masked, 8254 PIT silenced.\n");
}

/* =========================================================================
 * 2. RTE 并发安全读写、单引脚屏蔽/解屏蔽与定向 EOI 接口
 * ========================================================================= */

/**
 * @brief 内部无锁辅助：直接经柔性数组 shadow_rtes[] 单次 MMIO 写切换引脚 Mask 位
 *
 * 由于 shadow_rtes[] 内嵌于 ioapic_device_t 尾部，必为有效内存，无需空指针检查，
 * 且直接修改内存镜像后单次写入低 32 位，省去一次高开销的 MMIO 读-改-写往返。
 * 调用方必须已持有 dev->lock 且已校验 dev / hw_res / pin 合法性。
 */
static inline void ioapic_set_pin_mask_unlocked(ioapic_device_t *dev, uint8 pin, uint8 masked) {
    uint8 low_idx = (uint8)(IOAPIC_REG_REDTBL_BASE + ((uint32)pin * 2U));

    IOAPIC_RTE_SET_MASK(dev->shadow_rtes[pin], masked);
    ioapic_write_unlocked(dev, low_idx, IOAPIC_RTE_LOW(dev->shadow_rtes[pin]));
}

/**
 * @brief 读取指定 IOAPIC 引脚的当前 64 位硬件 RTE
 *
 * 直接从硬件寄存器读取（包含实时 Delivery Status 与 Remote IRR 只读位），
 * 在单控制器关中断自旋锁保护下连续读出低 32 位与高 32 位并拼装。
 *
 * @param dev 目标 IOAPIC 设备描述符
 * @param pin 局部引脚号（0 .. max_intr_entries - 1）
 * @return ioapic_rte_t 当前 64 位 RTE 值；参数非法返回全屏蔽占位值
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

    spin_lock_irqsave(&dev->lock, &irq_flags);
    uint32 low  = ioapic_read_unlocked(dev, low_idx);
    uint32 high = ioapic_read_unlocked(dev, high_idx);
    spin_unlock_irqrestore(&dev->lock, irq_flags);

    return IOAPIC_RTE_FROM_DWORDS(low, high);
}

/**
 * @brief 原子安全写入指定 IOAPIC 引脚的 64 位 RTE
 *
 * 整个“先屏蔽低 32 位 -> 写高 32 位 ->（按需）解除屏蔽低 32 位 -> 刷新 shadow_rtes[]”
 * 过程均在单控制器关中断自旋锁保护下完成：
 *   - 防止先写高 32 位或先写低 32 位期间，硬件以“旧目标+新向量”或“新目标+旧向量”发出幽灵中断；
 *   - 防止多核并发访问同一颗 IOAPIC 时相互踩踏 IOREGSEL 索引寄存器。
 *
 * @param dev 目标 IOAPIC 设备描述符
 * @param pin 局部引脚号（0 .. max_intr_entries - 1）
 * @param rte 待写入的 64 位 RTE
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

    /* 1. 先写入带 Mask=1 的低 32 位，确保切换目标 CPU 期间不会触发幽灵中断 */
    ioapic_write_unlocked(dev, low_idx, masked_low);

    /* 2. 再写入高 32 位（目标 Local APIC ID / 逻辑目标掩码） */
    ioapic_write_unlocked(dev, high_idx, final_high);

    /* 3. 若调用方期望解除屏蔽（Mask=0），最后补写一次正式低 32 位生效 */
    if (IOAPIC_RTE_GET_MASK(rte) == IOAPIC_UNMASKED) {
        ioapic_write_unlocked(dev, low_idx, final_low);
    }

    /* 4. 同步刷新尾部柔性数组镜像 RTE，确保与硬件最终配置严格一致 */
    dev->shadow_rtes[pin] = rte;

    spin_unlock_irqrestore(&dev->lock, irq_flags);
}

/**
 * @brief 内部公共辅助：加锁切换单个引脚的 Mask 位
 */
static void ioapic_set_pin_mask(ioapic_device_t *dev, uint8 pin, uint8 masked) {
    if (dev == NULL || dev->hw_res == NULL || (uint16)pin >= dev->max_intr_entries) {
        PR_ERROR("[IOAPIC] set_pin_mask invalid args (dev=%#lx, pin=%d)\n",
                 (uint64)dev, (int32)pin);
        return;
    }

    uint64 irq_flags;
    spin_lock_irqsave(&dev->lock, &irq_flags);
    ioapic_set_pin_mask_unlocked(dev, pin, masked);
    spin_unlock_irqrestore(&dev->lock, irq_flags);
}

/**
 * @brief 屏蔽指定 IOAPIC 的单个引脚
 */
void ioapic_mask_pin(ioapic_device_t *dev, uint8 pin) {
    ioapic_set_pin_mask(dev, pin, IOAPIC_MASKED);
}

/**
 * @brief 解除屏蔽指定 IOAPIC 的单个引脚
 */
void ioapic_unmask_pin(ioapic_device_t *dev, uint8 pin) {
    ioapic_set_pin_mask(dev, pin, IOAPIC_UNMASKED);
}

/**
 * @brief 向支持定向 EOI（硬件版本 >= 0x20）的 IOAPIC 发送 EOI
 *
 * 适用于电平触发（Level-Triggered）中断场景：当 Local APIC 开启
 * Suppress EOI Broadcast（SVR Bit 12）时，内核需手动写 EOIR 清除远程 IRR。
 * 该寄存器为独立 MMIO 偏移 0x40，无需经过 IOREGSEL，可直接原子写入。
 *
 * @param dev    目标 IOAPIC 设备描述符
 * @param vector 待应答的中断向量号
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
 * 3. 全局 GSI 寻址、按需 ISO 查询与按 GSI 路由封装
 * ========================================================================= */

/**
 * @brief 根据全局系统中断号（GSI）查找归属的 IOAPIC 控制器与局部引脚号
 *
 * 每颗 IOAPIC 负责连续的全局中断区间 [gsi_base, gsi_base + max_intr_entries - 1]。
 *
 * @param gsi     全局系统中断号
 * @param out_pin 若非 NULL，返回对应的局部引脚号（gsi - dev->gsi_base）
 * @return ioapic_device_t* 匹配的 IOAPIC 设备指针，未命中返回 NULL
 */
ioapic_device_t *ioapic_find_by_gsi(uint32 gsi, uint8 *out_pin) {
    if (ioapic_info.devices == NULL) {
        return NULL;
    }

    for (uint32 i = 0U; i < ioapic_info.ioapic_count; i++) {
        ioapic_device_t *dev = ioapic_info.devices[i];
        if (dev == NULL || dev->hw_res == NULL || dev->max_intr_entries == 0U) {
            continue;
        }
        if (gsi >= dev->gsi_base && gsi < dev->gsi_base + (uint32)dev->max_intr_entries) {
            if (out_pin != NULL) {
                *out_pin = (uint8)(gsi - dev->gsi_base);
            }
            return dev;
        }
    }

    return NULL;
}

/**
 * @brief 按需直查 ACPI MADT ISO，解析传统 ISA IRQ（如 ACPI SCI）对应的最终 GSI 与电气属性
 *
 * 严格遵循 ACPI Pull 架构：不在内存中常驻缓存 ISO 数组，直接通过 O(1) 缓存的
 * ACPI_FOR_EACH_SUBTABLE 实时扫描 MADT 中的 MADT_TYPE_ISO 子表。
 * 若未命中覆盖项，则回退为 ISA 总线默认规则（恒等映射、高电平有效、边沿触发）。
 *
 * @param isa_irq          传统 ISA IRQ 号（0 .. 15）
 * @param out_polarity     输出引脚极性（IOAPIC_POLARITY_HIGH / LOW），可传 NULL
 * @param out_trigger_mode 输出触发模式（IOAPIC_TRIGGER_EDGE / LEVEL），可传 NULL
 * @return uint32          最终对应的全局系统中断号（GSI）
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

        /* 解析极性标志（Bit [1:0]：00 遵循总线默认，01 高电平有效，11 低电平有效） */
        uint16 pol_bits = (uint16)(iso->flags & MADT_INTI_POLARITY_MASK);
        if (pol_bits == MADT_INTI_POLARITY_LOW) {
            polarity = IOAPIC_POLARITY_LOW;
        } else if (pol_bits == MADT_INTI_POLARITY_HIGH) {
            polarity = IOAPIC_POLARITY_HIGH;
        }

        /* 解析触发模式标志（Bit [3:2]：00 遵循总线默认，01 边沿触发，11 电平触发） */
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

/**
 * @brief 按全局 GSI 屏蔽中断
 */
void ioapic_mask_gsi(uint32 gsi) {
    uint8 pin = 0U;
    ioapic_device_t *dev = ioapic_find_by_gsi(gsi, &pin);
    if (dev == NULL) {
        PR_ERROR("[IOAPIC] mask_gsi: no controller owns GSI %d\n", (int32)gsi);
        return;
    }
    ioapic_mask_pin(dev, pin);
}

/**
 * @brief 按全局 GSI 解除屏蔽中断
 */
void ioapic_unmask_gsi(uint32 gsi) {
    uint8 pin = 0U;
    ioapic_device_t *dev = ioapic_find_by_gsi(gsi, &pin);
    if (dev == NULL) {
        PR_ERROR("[IOAPIC] unmask_gsi: no controller owns GSI %d\n", (int32)gsi);
        return;
    }
    ioapic_unmask_pin(dev, pin);
}

/**
 * @brief 按全局 GSI 路由并写入完整 64 位 RTE
 *
 * @param gsi 全局系统中断号
 * @param rte 目标 64 位 RTE 配置
 * @return int32 成功返回 0，未找到归属控制器返回 -1
 */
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
 * @brief 纯硬件重置单个 IOAPIC：将全部引脚写入安全屏蔽初始态（零动态分配，可重复调用）
 *
 * 将所有引脚配置为：
 *   - Mask = 1（彻底屏蔽，待上层中断框架或外设驱动显式配置后再解屏蔽）；
 *   - Trigger = Edge、Polarity = High、Delivery = Fixed；
 *   - Vector = 0x20（合法外部中断向量下界，防止硅片缺陷芯片误发 0x00 异常）。
 * 同时经 ioapic_write_rte 自动同步刷新尾部柔性数组 shadow_rtes[]。
 *
 * @param dev 已完成柔性数组分配且 hw_res 有效的 IOAPIC 描述符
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
 * @brief 深度休眠（S3）唤醒恢复单个 IOAPIC 的全部硬件重定向表项（零动态分配）
 *
 * S3 断电唤醒后，内核页表与 shadow_rtes[] 仍完好保留在 DRAM 中，但 IOAPIC 芯片内部
 * 寄存器已随断电复位。由于 shadow_rtes[] 为内嵌柔性数组，直接逐条回刷进硬件即可。
 *
 * @param dev 目标 IOAPIC 设备描述符
 */
void ioapic_resume_device(ioapic_device_t *dev) {
    if (dev == NULL || dev->hw_res == NULL || dev->max_intr_entries == 0U) {
        return;
    }

    for (uint16 pin = 0U; pin < dev->max_intr_entries; pin++) {
        ioapic_write_rte(dev, (uint8)pin, dev->shadow_rtes[pin]);
    }
}

/**
 * @brief 深度休眠（S3）全局唤醒恢复入口
 *
 * 必须在唤醒早期、开中断（sti）之前由 BSP 调用：
 *   1) 重新屏蔽 8259A（防止 BIOS 唤醒路径将其重新打开）；
 *   2) 逐颗回刷所有已初始化 IOAPIC 的全部 RTE。
 */
void ioapic_resume(void) {
    _8259A_8254_disable();

    if (ioapic_info.devices == NULL) {
        return;
    }

    for (uint32 i = 0U; i < ioapic_info.ioapic_count; i++) {
        ioapic_resume_device(ioapic_info.devices[i]);
    }

    PR_INFO("[IOAPIC] Resumed %d IOAPIC controller(s) from shadow RTEs.\n",
            (int32)ioapic_info.ioapic_count);
}