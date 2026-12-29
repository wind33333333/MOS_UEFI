#pragma once
#include "moslib.h"
#include "../device_core/platform_bus.h"

/**
 * @file ioapic.h
 * @brief x86-64 I/O APIC 硬件控制器驱动头文件（2 层继承 + driver_data 组合模型）
 *
 * 架构设计要点：
 *   1. 纯 uint64 位域宏管理 64 位 RTE（彻底避免 C 位域结构体在不同编译器下的位序/对齐风险）；
 *   2. 严格遵循“2 层继承 + driver_data 组合”模型（对齐 Linux 驱动模型）：
 *      - 枚举层（ioapic_init.c）仅解析 ACPI MADT，通过 platform_device_alloc() 构造标准
 *        platform_device_t（附带 MMIO 资源与只读 ioapic_plat_data_t）；
 *      - 驱动层（ioapic.c）在 probe() 中映射 MMIO、读取实际引脚数，独立分配纯驱动私有结构体
 *        ioapic_device_t（头部 + 尾部柔性数组 shadow_rtes[]），经 platform_set_drvdata() 绑定；
 *      - 卸载驱动（remove）时仅释放 ioapic_device_t，底层 platform_device_t 节点不受影响。
 *   3. 严格遵循 ACPI Pull 模式：MADT ISO 中断源覆盖不常驻内存，按需通过 ioapic_isa_irq_to_gsi() 查询；
 *   4. 职责聚焦纯硬件寄存器控制与 S3 唤醒回刷，引脚分配与生命周期留给上层中断框架统一调度。
 */

/* =========================================================================
 * 1. IOAPIC 重定向表项（Redirection Table Entry, RTE）类型与位域读写宏
 *
 * Intel 82093AA IOAPIC 64 位 RTE 硬件位布局：
 *   [7:0]   Vector          中断向量号（0x10..0xFE，外部设备中断通常分配 0x20..0xEF）
 *   [10:8]  Delivery Mode   投递模式（Fixed / Lowest / SMI / NMI / INIT / ExtINT）
 *   [11]    Dest Mode       目标寻址模式（0 = 物理 Local APIC ID，1 = 逻辑目标掩码）
 *   [12]    Delivery Status 投递状态（硬件只读：0 = Idle，1 = Send Pending）
 *   [13]    Pin Polarity    引脚极性（0 = 高电平/上升沿有效，1 = 低电平/下降沿有效）
 *   [14]    Remote IRR      远程 IRR 状态（硬件只读，仅电平触发模式有效）
 *   [15]    Trigger Mode    触发方式（0 = 边沿触发 Edge，1 = 电平触发 Level）
 *   [16]    Interrupt Mask  屏蔽位（0 = 允许投递，1 = 屏蔽该引脚）
 *   [55:17] Reserved        保留位（必须置 0）
 *   [63:56] Destination     目标 CPU 的 8 位 Local APIC ID（或逻辑目标掩码）
 * ========================================================================= */

typedef uint64 ioapic_rte_t;

/* -------------------- 1.1 各字段位偏移（Shift）与原始位宽掩码 -------------------- */

#define IOAPIC_RTE_VECTOR_SHIFT         0U
#define IOAPIC_RTE_VECTOR_RAW_MASK      0xFFULL
#define IOAPIC_RTE_VECTOR_MASK          (IOAPIC_RTE_VECTOR_RAW_MASK << IOAPIC_RTE_VECTOR_SHIFT)

#define IOAPIC_RTE_DELIV_MODE_SHIFT     8U
#define IOAPIC_RTE_DELIV_MODE_RAW_MASK  0x7ULL
#define IOAPIC_RTE_DELIV_MODE_MASK      (IOAPIC_RTE_DELIV_MODE_RAW_MASK << IOAPIC_RTE_DELIV_MODE_SHIFT)

#define IOAPIC_RTE_DEST_MODE_SHIFT      11U
#define IOAPIC_RTE_DEST_MODE_RAW_MASK   0x1ULL
#define IOAPIC_RTE_DEST_MODE_MASK       (IOAPIC_RTE_DEST_MODE_RAW_MASK << IOAPIC_RTE_DEST_MODE_SHIFT)

#define IOAPIC_RTE_DELIV_STAT_SHIFT     12U
#define IOAPIC_RTE_DELIV_STAT_RAW_MASK  0x1ULL
#define IOAPIC_RTE_DELIV_STAT_MASK      (IOAPIC_RTE_DELIV_STAT_RAW_MASK << IOAPIC_RTE_DELIV_STAT_SHIFT)

#define IOAPIC_RTE_POLARITY_SHIFT       13U
#define IOAPIC_RTE_POLARITY_RAW_MASK    0x1ULL
#define IOAPIC_RTE_POLARITY_MASK        (IOAPIC_RTE_POLARITY_RAW_MASK << IOAPIC_RTE_POLARITY_SHIFT)

#define IOAPIC_RTE_REMOTE_IRR_SHIFT     14U
#define IOAPIC_RTE_REMOTE_IRR_RAW_MASK  0x1ULL
#define IOAPIC_RTE_REMOTE_IRR_MASK      (IOAPIC_RTE_REMOTE_IRR_RAW_MASK << IOAPIC_RTE_REMOTE_IRR_SHIFT)

#define IOAPIC_RTE_TRIGGER_SHIFT        15U
#define IOAPIC_RTE_TRIGGER_RAW_MASK     0x1ULL
#define IOAPIC_RTE_TRIGGER_MASK         (IOAPIC_RTE_TRIGGER_RAW_MASK << IOAPIC_RTE_TRIGGER_SHIFT)

#define IOAPIC_RTE_MASK_SHIFT           16U
#define IOAPIC_RTE_MASK_RAW_MASK        0x1ULL
#define IOAPIC_RTE_MASK_BIT             (IOAPIC_RTE_MASK_RAW_MASK << IOAPIC_RTE_MASK_SHIFT)

#define IOAPIC_RTE_DEST_SHIFT           56U
#define IOAPIC_RTE_DEST_RAW_MASK        0xFFULL
#define IOAPIC_RTE_DEST_MASK            (IOAPIC_RTE_DEST_RAW_MASK << IOAPIC_RTE_DEST_SHIFT)

/* -------------------- 1.2 RTE 语义常量枚举 -------------------- */

#define IOAPIC_DELIV_FIXED              0U /* 固定投递到目标 APIC */
#define IOAPIC_DELIV_LOWEST             1U /* 投递到最低优先级处理器 */
#define IOAPIC_DELIV_SMI                2U /* 系统管理中断（向量必须为 0） */
#define IOAPIC_DELIV_NMI                4U /* 不可屏蔽中断（忽略向量号） */
#define IOAPIC_DELIV_INIT               5U /* INIT 信号 */
#define IOAPIC_DELIV_EXTINT             7U /* 兼容外部 8259A 中断 */

#define IOAPIC_DEST_PHYSICAL            0U /* 物理模式：Destination 为目标 LAPIC ID */
#define IOAPIC_DEST_LOGICAL             1U /* 逻辑模式：Destination 为逻辑目标掩码 */

#define IOAPIC_POLARITY_HIGH            0U /* 高电平 / 上升沿有效 */
#define IOAPIC_POLARITY_LOW             1U /* 低电平 / 下降沿有效 */

#define IOAPIC_TRIGGER_EDGE             0U /* 边沿触发（Edge） */
#define IOAPIC_TRIGGER_LEVEL            1U /* 电平触发（Level） */

#define IOAPIC_UNMASKED                 0U /* 解除屏蔽，允许向 CPU 投递中断 */
#define IOAPIC_MASKED                   1U /* 屏蔽该引脚，阻断中断投递 */

/* -------------------- 1.3 高低 32 位拆分、拼装与全字段读写宏 -------------------- */

/** 提取 64 位 RTE 低 32 位（对应内部寄存器索引 0x10 + 2 * pin） */
#define IOAPIC_RTE_LOW(rte) \
    ((uint32)((uint64)(rte) & 0xFFFFFFFFULL))

/** 提取 64 位 RTE 高 32 位（对应内部寄存器索引 0x10 + 2 * pin + 1） */
#define IOAPIC_RTE_HIGH(rte) \
    ((uint32)(((uint64)(rte) >> 32) & 0xFFFFFFFFULL))

/** 由高低 32 位拼装完整 64 位 RTE */
#define IOAPIC_RTE_FROM_DWORDS(low, high) \
    ((ioapic_rte_t)(((uint64)(uint32)(high) << 32) | (uint64)(uint32)(low)))

/* 单字段编码宏（可按位或组合） */
#define IOAPIC_RTE_ENCODE_VECTOR(v)     (((uint64)(v) & IOAPIC_RTE_VECTOR_RAW_MASK)     << IOAPIC_RTE_VECTOR_SHIFT)
#define IOAPIC_RTE_ENCODE_DELIV_MODE(v) (((uint64)(v) & IOAPIC_RTE_DELIV_MODE_RAW_MASK) << IOAPIC_RTE_DELIV_MODE_SHIFT)
#define IOAPIC_RTE_ENCODE_DEST_MODE(v)  (((uint64)(v) & IOAPIC_RTE_DEST_MODE_RAW_MASK)  << IOAPIC_RTE_DEST_MODE_SHIFT)
#define IOAPIC_RTE_ENCODE_POLARITY(v)   (((uint64)(v) & IOAPIC_RTE_POLARITY_RAW_MASK)   << IOAPIC_RTE_POLARITY_SHIFT)
#define IOAPIC_RTE_ENCODE_TRIGGER(v)    (((uint64)(v) & IOAPIC_RTE_TRIGGER_RAW_MASK)    << IOAPIC_RTE_TRIGGER_SHIFT)
#define IOAPIC_RTE_ENCODE_MASK(v)       (((uint64)(v) & IOAPIC_RTE_MASK_RAW_MASK)       << IOAPIC_RTE_MASK_SHIFT)
#define IOAPIC_RTE_ENCODE_DEST(v)       (((uint64)(v) & IOAPIC_RTE_DEST_RAW_MASK)       << IOAPIC_RTE_DEST_SHIFT)

/* 单字段提取宏 */
#define IOAPIC_RTE_GET_VECTOR(rte)      ((uint8)(((uint64)(rte) >> IOAPIC_RTE_VECTOR_SHIFT)     & IOAPIC_RTE_VECTOR_RAW_MASK))
#define IOAPIC_RTE_GET_DELIV_MODE(rte)  ((uint8)(((uint64)(rte) >> IOAPIC_RTE_DELIV_MODE_SHIFT) & IOAPIC_RTE_DELIV_MODE_RAW_MASK))
#define IOAPIC_RTE_GET_DEST_MODE(rte)   ((uint8)(((uint64)(rte) >> IOAPIC_RTE_DEST_MODE_SHIFT)  & IOAPIC_RTE_DEST_MODE_RAW_MASK))
#define IOAPIC_RTE_GET_DELIV_STAT(rte)  ((uint8)(((uint64)(rte) >> IOAPIC_RTE_DELIV_STAT_SHIFT) & IOAPIC_RTE_DELIV_STAT_RAW_MASK))
#define IOAPIC_RTE_GET_POLARITY(rte)    ((uint8)(((uint64)(rte) >> IOAPIC_RTE_POLARITY_SHIFT)   & IOAPIC_RTE_POLARITY_RAW_MASK))
#define IOAPIC_RTE_GET_REMOTE_IRR(rte)  ((uint8)(((uint64)(rte) >> IOAPIC_RTE_REMOTE_IRR_SHIFT) & IOAPIC_RTE_REMOTE_IRR_RAW_MASK))
#define IOAPIC_RTE_GET_TRIGGER(rte)     ((uint8)(((uint64)(rte) >> IOAPIC_RTE_TRIGGER_SHIFT)    & IOAPIC_RTE_TRIGGER_RAW_MASK))
#define IOAPIC_RTE_GET_MASK(rte)        ((uint8)(((uint64)(rte) >> IOAPIC_RTE_MASK_SHIFT)       & IOAPIC_RTE_MASK_RAW_MASK))
#define IOAPIC_RTE_GET_DEST(rte)        ((uint8)(((uint64)(rte) >> IOAPIC_RTE_DEST_SHIFT)       & IOAPIC_RTE_DEST_RAW_MASK))

/* 单字段原地更新宏 */
#define IOAPIC_RTE_SET_VECTOR(rte, v) \
    do { (rte) = ((ioapic_rte_t)(rte) & ~IOAPIC_RTE_VECTOR_MASK)     | IOAPIC_RTE_ENCODE_VECTOR(v);     } while (0)
#define IOAPIC_RTE_SET_DELIV_MODE(rte, v) \
    do { (rte) = ((ioapic_rte_t)(rte) & ~IOAPIC_RTE_DELIV_MODE_MASK) | IOAPIC_RTE_ENCODE_DELIV_MODE(v); } while (0)
#define IOAPIC_RTE_SET_DEST_MODE(rte, v) \
    do { (rte) = ((ioapic_rte_t)(rte) & ~IOAPIC_RTE_DEST_MODE_MASK)  | IOAPIC_RTE_ENCODE_DEST_MODE(v);  } while (0)
#define IOAPIC_RTE_SET_POLARITY(rte, v) \
    do { (rte) = ((ioapic_rte_t)(rte) & ~IOAPIC_RTE_POLARITY_MASK)   | IOAPIC_RTE_ENCODE_POLARITY(v);   } while (0)
#define IOAPIC_RTE_SET_TRIGGER(rte, v) \
    do { (rte) = ((ioapic_rte_t)(rte) & ~IOAPIC_RTE_TRIGGER_MASK)    | IOAPIC_RTE_ENCODE_TRIGGER(v);    } while (0)
#define IOAPIC_RTE_SET_MASK(rte, v) \
    do { (rte) = ((ioapic_rte_t)(rte) & ~IOAPIC_RTE_MASK_BIT)        | IOAPIC_RTE_ENCODE_MASK(v);       } while (0)
#define IOAPIC_RTE_SET_DEST(rte, v) \
    do { (rte) = ((ioapic_rte_t)(rte) & ~IOAPIC_RTE_DEST_MASK)       | IOAPIC_RTE_ENCODE_DEST(v);       } while (0)

/** 一站式构造 64 位 RTE（所有硬件保留位与只读位自动置 0） */
#define IOAPIC_RTE_MAKE(vector, deliv_mode, dest_mode, polarity, trigger, mask, dest) \
    ((ioapic_rte_t)(IOAPIC_RTE_ENCODE_VECTOR(vector)         | \
                    IOAPIC_RTE_ENCODE_DELIV_MODE(deliv_mode) | \
                    IOAPIC_RTE_ENCODE_DEST_MODE(dest_mode)   | \
                    IOAPIC_RTE_ENCODE_POLARITY(polarity)     | \
                    IOAPIC_RTE_ENCODE_TRIGGER(trigger)       | \
                    IOAPIC_RTE_ENCODE_MASK(mask)             | \
                    IOAPIC_RTE_ENCODE_DEST(dest)))

/* =========================================================================
 * 2. IOAPIC 内部寄存器索引、平台匹配标识与 MMIO 寄存器窗口
 * ========================================================================= */

#define IOAPIC_REG_ID           0x00U /* IOAPIC ID 寄存器（Bit [27:24]） */
#define IOAPIC_REG_VER          0x01U /* 版本与最大引脚数寄存器（[7:0]=Ver, [23:16]=MRE） */
#define IOAPIC_REG_ARB          0x02U /* 总线仲裁 ID 寄存器 */
#define IOAPIC_REG_REDTBL_BASE  0x10U /* 重定向表基索引（第 pin 针占用 0x10+2*pin 与 +1） */

/** 支持独立 MMIO 定向 EOI 寄存器（偏移 0x40）的最低硬件版本 */
#define IOAPIC_VER_EOI_MIN      0x20U

/** platform_bus 兼容性匹配字符串（供 platform_bus_match 自动撮合 ioapic_driver） */
#define IOAPIC_COMPATIBLE_STR   "x86,ioapic"

/* MADT MPS INTI Flags（用于按需解码 ISO 条目的极性与触发模式） */
#define MADT_INTI_POLARITY_MASK 0x0003U /* Bit [1:0]: 00=默认, 01=高有效, 11=低有效 */
#define MADT_INTI_POLARITY_HIGH 0x0001U
#define MADT_INTI_POLARITY_LOW  0x0003U
#define MADT_INTI_TRIGGER_MASK  0x000CU /* Bit [3:2]: 00=默认, 01=边沿, 11=电平 */
#define MADT_INTI_TRIGGER_EDGE  0x0004U
#define MADT_INTI_TRIGGER_LEVEL 0x000CU

/**
 * @brief IOAPIC MMIO 寄存器窗口（所有硬件寄存器均标记 volatile 防止编译器优化或重排）
 */
typedef struct {
    volatile uint32 reg_sel;       /* 偏移 0x00：IOREGSEL 间接寻址索引寄存器 */
    uint32          reserved1[3];  /* 偏移 0x04..0x0C：保留填充 */
    volatile uint32 reg_win;       /* 偏移 0x10：IOWIN    32 位数据读写窗口 */
    uint32          reserved2[11]; /* 偏移 0x14..0x3C：保留填充 */
    volatile uint32 reg_eoi;       /* 偏移 0x40：EOIR     定向 EOI 寄存器（Ver >= 0x20 有效） */
} __attribute__((packed)) ioapic_hw_res_t;

/* 编译期硬件偏移防线 */
_Static_assert(sizeof(ioapic_rte_t) == 8U, "ioapic_rte_t must be 64-bit");
_Static_assert(__builtin_offsetof(ioapic_hw_res_t, reg_sel) == 0x00U, "IOREGSEL offset mismatch");
_Static_assert(__builtin_offsetof(ioapic_hw_res_t, reg_win) == 0x10U, "IOWIN offset mismatch");
_Static_assert(__builtin_offsetof(ioapic_hw_res_t, reg_eoi) == 0x40U, "EOIR offset mismatch");

/* =========================================================================
 * 3. 固件平台元数据（platform_data）与纯驱动私有上下文（driver_data）
 *
 * 彻底告别 3 层继承：
 *   - 枚举层通过 platform_device_alloc() 携带只读 ioapic_plat_data_t；
 *   - 驱动层在 probe() 中按实际引脚数分配 ioapic_device_t + shadow_rtes[]，
 *     通过 platform_set_drvdata(pdev, ioapic) 组合挂载到 device_t.driver_data。
 * ========================================================================= */

/**
 * @brief ACPI MADT 枚举层传递给 IOAPIC 驱动的只读平台元数据（存入 pdev->platform_data）
 */
typedef struct {
    uint8  id;       /* ACPI MADT 声明的 IOAPIC 硬件 ID */
    uint32 gsi_base; /* 本芯片负责的起始全局系统中断号（GSI Base） */
} ioapic_plat_data_t;

/**
 * @brief IOAPIC 驱动私有运行时上下文（纯组合对象，不继承 platform_device_t）
 *
 * 内存连续布局（在 ioapic_plat_probe 中单次 kzalloc，在 ioapic_plat_remove 中 kfree）：
 *   [ ioapic_device_t 头部 | shadow_rtes[0] | ... | shadow_rtes[max_intr_entries - 1] ]
 */
typedef struct ioapic_device_t {
    platform_device_t *pdev;             /* 反向指向所属平台设备（组合关系，非内嵌继承） */

    uint64             phys_addr;        /* MMIO 物理基地址（来自 platform_get_resource） */
    ioapic_hw_res_t   *hw_res;           /* 经 io_remap 映射后的内核非缓存 MMIO 虚拟基址 */
    uint32             lock;             /* 单控制器 SMP + IRQ 并发自旋锁（保护 IOREGSEL+IOWIN 原子性） */

    uint8              id;               /* ACPI MADT 声明的 IOAPIC 硬件 ID */
    uint8              version;          /* 硬件版本号（来自 IOAPIC_REG_VER[7:0]） */
    uint16             max_intr_entries; /* 本芯片支持的总引脚数（1..256，用 uint16 防止 256 溢出） */
    uint32             gsi_base;         /* 本芯片负责的起始全局系统中断号（GSI Base） */

    /**
     * 尾部柔性数组：纯硬件镜像 RTE 数组（长度 = max_intr_entries）
     *   - 用于 Mask/Unmask 单次 MMIO 写加速（省去先读后写）；
     *   - 用于 S3 休眠唤醒后直接将全部表项原样回刷至复位后的芯片寄存器。
     */
    ioapic_rte_t       shadow_rtes[];
} ioapic_device_t;

/** 全局 IOAPIC 平台驱动实例（在 ioapic.c 中实现，由 ioapic_init 注册至 platform_bus） */
extern platform_driver_t ioapic_driver;

/* =========================================================================
 * 4. 底层无锁 MMIO 间接读写原语（调用方必须已持有 dev->lock 且关本地中断）
 * ========================================================================= */

/** 无锁读取 IOAPIC 内部 32 位寄存器（写 IOREGSEL -> 读 IOWIN） */
static inline uint32 ioapic_read_unlocked(const ioapic_device_t *dev, uint8 index) {
    ioapic_hw_res_t *hw = dev->hw_res;
    hw->reg_sel = (uint32)index;
    return hw->reg_win;
}

/** 无锁写入 IOAPIC 内部 32 位寄存器（写 IOREGSEL -> 写 IOWIN） */
static inline void ioapic_write_unlocked(ioapic_device_t *dev, uint8 index, uint32 val) {
    ioapic_hw_res_t *hw = dev->hw_res;
    hw->reg_sel = (uint32)index;
    hw->reg_win = val;
}

/* =========================================================================
 * 5. 对外 API 声明
 * ========================================================================= */

/** 注册 ioapic_driver 并单遍扫描 ACPI MADT 注册全部 IOAPIC 平台设备（自动触发 probe） */
void ioapic_init(void);

/** 按 MADT PCAT_COMPAT 标志安全重映射并全屏蔽传统双 8259A PIC，同时静默 8254 PIT */
void _8259A_8254_disable(void);

/** 纯硬件重置单个 IOAPIC：全引脚写入安全屏蔽态并同步刷新 shadow_rtes[] */
void ioapic_reset_device(ioapic_device_t *dev);

/** S3 唤醒恢复单个 IOAPIC：将 shadow_rtes[] 全量回刷至硬件重定向表 */
void ioapic_resume_device(ioapic_device_t *dev);

/** S3 全局唤醒恢复兼容入口（如通过 device_resume_all() 唤醒则会自动触发 ioapic_plat_resume） */
void ioapic_resume(void);

/** 通过遍历 g_irqchip_class 功能类反查负责指定全局 GSI 的 IOAPIC 控制器与局部引脚号 */
ioapic_device_t *ioapic_find_by_gsi(uint32 gsi, uint8 *out_pin);

/** 按需直查 ACPI MADT ISO，解析传统 ISA IRQ（如 ACPI SCI）对应的最终 GSI、极性与触发模式 */
uint32 ioapic_isa_irq_to_gsi(uint8 isa_irq, uint8 *out_polarity, uint8 *out_trigger_mode);

/** 并发安全读取/写入指定 IOAPIC 引脚的完整 64 位 RTE */
ioapic_rte_t ioapic_read_rte(ioapic_device_t *dev, uint8 pin);
void         ioapic_write_rte(ioapic_device_t *dev, uint8 pin, ioapic_rte_t rte);

/** 屏蔽/解除屏蔽单个 IOAPIC 引脚（经 shadow_rtes[] 单次 MMIO 写加速） */
void ioapic_mask_pin(ioapic_device_t *dev, uint8 pin);
void ioapic_unmask_pin(ioapic_device_t *dev, uint8 pin);

/** 按全局 GSI 屏蔽、解屏蔽或写入完整 64 位路由 RTE */
void  ioapic_mask_gsi(uint32 gsi);
void  ioapic_unmask_gsi(uint32 gsi);
int32 ioapic_route_gsi(uint32 gsi, ioapic_rte_t rte);

/** 向支持定向 EOI（硬件版本 >= 0x20）的 IOAPIC 发送定向 EOI */
void ioapic_eoi(ioapic_device_t *dev, uint8 vector);