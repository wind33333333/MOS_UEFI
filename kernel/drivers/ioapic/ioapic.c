#include "ioapic.h"
#include "acpi.h"
#include "slub.h"
#include "printk.h"
#include "vmalloc.h"

/* 全局 IOAPIC 拓扑信息实例（由 ioapic_init 扫描 ACPI MADT 动态填充） */
ioapic_info_t ioapic_info = {0};

/* MADT 主表标志位：Bit 0 为 1 表示主板存在传统双 8259A PIC */
#define MADT_FLAG_PCAT_COMPAT 0x01U

/* =========================================================================
 * 1. 底层无锁 MMIO 寄存器读写原语（调用方必须已持有 dev->lock 且关本地中断）
 * ========================================================================= */

/**
 * @brief 读取 IOAPIC 内部 32 位寄存器（无锁版本）
 *
 * IOAPIC 采用“索引寄存器 IOREGSEL + 数据窗口 IOWIN”两步间接访问机制，
 * 必须在关中断自旋锁保护下连续执行，防止多核或中断嵌套冲掉 reg_sel 索引。
 */
static inline uint32 ioapic_read_unlocked(const ioapic_device_t *dev, uint8 index) {
    ioapic_hw_res_t *hw = dev->hw_res;
    hw->reg_sel = (uint32)index;
    return hw->reg_win;
}

/**
 * @brief 写入 IOAPIC 内部 32 位寄存器（无锁版本）
 */
static inline void ioapic_write_unlocked(ioapic_device_t *dev, uint8 index, uint32 val) {
    ioapic_hw_res_t *hw = dev->hw_res;
    hw->reg_sel = (uint32)index;
    hw->reg_win = val;
}

/* =========================================================================
 * 2. 传统 8259A PIC 与 8254 PIT 安全禁用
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
 *
 * @param madt ACPI MADT 主表只读指针（允许为 NULL）
 */
static void _8259A_8254_disable(const madt_t *madt) {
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
 * 3. RTE 并发安全读写与单引脚屏蔽/解屏蔽接口
 * ========================================================================= */

/**
 * @brief 读取指定 IOAPIC 引脚的当前 64 位硬件 RTE
 *
 * 直接从硬件寄存器读取（包含实时 Delivery Status 与 Remote IRR 只读位）。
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
 * 整个“先屏蔽低 32 位 -> 写高 32 位 ->（按需）解除屏蔽低 32 位 -> 更新 shadow_rtes”
 * 过程均在单控制器关中断自旋锁保护下完成，杜绝幽灵中断与 SMP 索引错乱。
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

    uint8  low_idx  = (uint8)(IOAPIC_REG_REDTBL_BASE + ((uint32)pin * 2U));
    uint8  high_idx = (uint8)(low_idx + 1U);
    uint32 final_low  = IOAPIC_RTE_LOW(rte);
    uint32 final_high = IOAPIC_RTE_HIGH(rte);
    uint32 masked_low = final_low | (uint32)IOAPIC_RTE_MASK_BIT;
    uint64 irq_flags;

    spin_lock_irqsave(&dev->lock, &irq_flags);

    /* 1. 先写入带 Mask=1 的低 32 位，确保切换目标 CPU 期间不会触发幽灵中断 */
    ioapic_write_unlocked(dev, low_idx, masked_low);

    /* 2. 再写入高 32 位（目标 Local APIC ID） */
    ioapic_write_unlocked(dev, high_idx, final_high);

    /* 3. 若调用方期望解除屏蔽（Mask=0），最后补写一次正式低 32 位生效 */
    if (IOAPIC_RTE_GET_MASK(rte) == IOAPIC_UNMASKED) {
        ioapic_write_unlocked(dev, low_idx, final_low);
    }

    /* 4. 同步刷新内存镜像 RTE */
    if (dev->shadow_rtes != NULL) {
        dev->shadow_rtes[pin] = rte;
    }

    spin_unlock_irqrestore(&dev->lock, irq_flags);
}

/**
 * @brief 内部公共辅助：快速切换单个引脚的 Mask 位（仅触发 1 次低 32 位 MMIO 写）
 */
static void ioapic_set_pin_mask(ioapic_device_t *dev, uint8 pin, uint8 masked) {
    if (dev == NULL || dev->hw_res == NULL || (uint16)pin >= dev->max_intr_entries) {
        PR_ERROR("[IOAPIC] set_pin_mask invalid args (dev=%#lx, pin=%d)\n",
                 (uint64)dev, (int32)pin);
        return;
    }

    uint8  low_idx = (uint8)(IOAPIC_REG_REDTBL_BASE + ((uint32)pin * 2U));
    uint64 irq_flags;

    spin_lock_irqsave(&dev->lock, &irq_flags);

    if (dev->shadow_rtes != NULL) {
        /* 优先命中内存镜像，省去一次高延迟 MMIO 读 */
        IOAPIC_RTE_SET_MASK(dev->shadow_rtes[pin], masked);
        ioapic_write_unlocked(dev, low_idx, IOAPIC_RTE_LOW(dev->shadow_rtes[pin]));
    } else {
        uint32 low = ioapic_read_unlocked(dev, low_idx);
        if (masked != 0U) {
            low |= (uint32)IOAPIC_RTE_MASK_BIT;
        } else {
            low &= ~(uint32)IOAPIC_RTE_MASK_BIT;
        }
        ioapic_write_unlocked(dev, low_idx, low);
    }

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
 * 用于电平触发（Level-Triggered）中断与 Local APIC Suppress EOI Broadcast 配合。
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
 * 4. 全局 GSI 寻址、ISA ISO 解析与按 GSI 路由封装
 * ========================================================================= */

/**
 * @brief 根据全局系统中断号（GSI）查找归属的 IOAPIC 控制器与局部引脚号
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
        ioapic_device_t *dev = &ioapic_info.devices[i];
        if (dev->hw_res == NULL || dev->max_intr_entries == 0U) {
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
 * @brief 解析传统 ISA IRQ 对应的最终 GSI、极性与触发模式
 *
 * 若 MADT Interrupt Source Override 表中存在针对该 ISA IRQ 的覆盖项（最常见如
 * ISA IRQ0 -> GSI 2、ISA IRQ9 SCI -> Level/Low），则返回覆盖后的 GSI 与电气属性；
 * 否则回退为 ISA 总线标准默认规则：恒等映射（GSI = isa_irq）、高电平有效、边沿触发。
 *
 * @param isa_irq          传统 ISA IRQ 号（0 .. 15）
 * @param out_polarity     输出引脚极性（IOAPIC_POLARITY_HIGH / LOW），可传 NULL
 * @param out_trigger_mode 输出触发模式（IOAPIC_TRIGGER_EDGE / LEVEL），可传 NULL
 * @return uint32          最终对应的全局系统中断号（GSI）
 */
uint32 ioapic_isa_irq_to_gsi(uint8 isa_irq, uint8 *out_polarity, uint8 *out_trigger_mode) {
    /* ISA 总线默认属性：恒等映射、高电平有效、边沿触发 */
    uint32 gsi      = (uint32)isa_irq;
    uint8  polarity = IOAPIC_POLARITY_HIGH;
    uint8  trigger  = IOAPIC_TRIGGER_EDGE;

    if (ioapic_info.isos != NULL) {
        for (uint32 i = 0U; i < ioapic_info.iso_count; i++) {
            const ioapic_iso_t *iso = &ioapic_info.isos[i];
            if (iso->irq_source != isa_irq) {
                continue;
            }

            gsi = iso->gsi;

            /* 解析极性标志（Bit [1:0]） */
            uint16 pol_bits = (uint16)(iso->flags & MADT_INTI_POLARITY_MASK);
            if (pol_bits == MADT_INTI_POLARITY_LOW) {
                polarity = IOAPIC_POLARITY_LOW;
            } else if (pol_bits == MADT_INTI_POLARITY_HIGH) {
                polarity = IOAPIC_POLARITY_HIGH;
            }

            /* 解析触发模式标志（Bit [3:2]） */
            uint16 trg_bits = (uint16)(iso->flags & MADT_INTI_TRIGGER_MASK);
            if (trg_bits == MADT_INTI_TRIGGER_LEVEL) {
                trigger = IOAPIC_TRIGGER_LEVEL;
            } else if (trg_bits == MADT_INTI_TRIGGER_EDGE) {
                trigger = IOAPIC_TRIGGER_EDGE;
            }
            break;
        }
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
 * 5. 单个 IOAPIC 硬件映射、版本探测与全引脚安全清零屏蔽
 * ========================================================================= */

/**
 * @brief 映射单个 IOAPIC 的 MMIO 空间、探测硬件参数、分配影子 RTE 并屏蔽全部引脚
 *
 * @param dev 已填充 phys_addr / id / gsi_base 的 IOAPIC 描述符
 * @return boolean 初始化成功返回 TRUE，MMIO 映射失败返回 FALSE
 */
static boolean ioapic_setup_device(ioapic_device_t *dev) {
    /* 1. 通过 vmalloc/ioremap 映射 4 KB 非缓存 MMIO 寄存器页 */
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

    /* 3. 为该控制器分配清零的内存镜像 RTE 数组，加速后续 Mask/Unmask */
    dev->shadow_rtes = (ioapic_rte_t *)kzalloc((uint64)dev->max_intr_entries * sizeof(ioapic_rte_t));
    if (dev->shadow_rtes == NULL) {
        PR_WARN("[IOAPIC] kzalloc shadow_rtes failed for id=%d, falling back to MMIO read.\n",
                (int32)dev->id);
    }

    /*
     * 4. 遍历全部引脚写入安全初始态：
     *    - Mask = 1（彻底屏蔽，待具体外设驱动显式注册后再解屏蔽）；
     *    - Trigger = Edge、Polarity = High、Delivery = Fixed；
     *    - Vector = 0x20（合法外部中断向量下界，防止存在硅片缺陷的芯片误发 0x00 除零异常）。
     */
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
    return TRUE;
}

/* =========================================================================
 * 6. IOAPIC 子系统初始化入口（扫描 ACPI MADT 动态构建拓扑）
 * ========================================================================= */

/**
 * @brief 初始化 IOAPIC 子系统
 *
 * 执行流程：
 *   1) 读取 ACPI MADT 主表，按 PCAT_COMPAT 标志安全重映射并禁用传统 8259A和8254；
 *   2) Pass 1 统计 MADT 中的 IOAPIC 控制器总数与 ISA ISO 重定向条目总数；
 *   3) 通过 kzalloc 精确分配 ioapic_info.devices 与 ioapic_info.isos 数组；
 *   4) Pass 2 填充 ISO 覆盖表与各 IOAPIC 描述符，依次完成 ioremap 与全引脚清零屏蔽。
 *
 * 前置依赖：acpi_init()、slub_init()、vmalloc_init() 均已完成。
 */
void ioapic_init(void) {
    const madt_t *madt = (const madt_t *)acpi_get_table(ACPI_SIG_APIC, 0U);

    /* 1. 优先处理传统 8259A（依赖 MADT 的 PCAT_COMPAT 标志位） */
    _8259A_8254_disable(madt);

    if (madt == NULL) {
        PR_ERROR("[IOAPIC] ACPI MADT table not found, cannot initialize IOAPIC.\n");
        return;
    }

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

    /* 5. Pass 2b：构建各 IOAPIC 描述符并执行 MMIO 映射与全引脚屏蔽 */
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

        if (ioapic_setup_device(dev) == TRUE) {
            active_cnt++;
        }
        dev_idx++;
    }

    PR_OK("[IOAPIC] Initialized %d/%d IOAPIC controller(s), %d ISA ISO override(s).\n",
          (int32)active_cnt, (int32)ioapic_info.ioapic_count, (int32)ioapic_info.iso_count);
}