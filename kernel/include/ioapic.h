#pragma once
#include "moslib.h"

/* =========================================================================
 * 1. IOAPIC 重定向表项（Redirection Table Entry, RTE）类型与位域读写宏
 *
 * 彻底摒弃 C 结构体位域（避免不同编译器位序/对齐实现差异），统一采用纯 uint64
 * 表示 64 位 RTE，并通过显式位移与掩码宏完成全字段编码、读取、原地修改与构造。
 *
 * Intel 82093AA IOAPIC 64 位 RTE 硬件位布局：
 *   [7:0]   Vector          中断向量号（0x10 .. 0xFE，外部设备通常使用 0x20 .. 0xEF）
 *   [10:8]  Delivery Mode   投递模式（Fixed / Lowest Priority / SMI / NMI / INIT / ExtINT）
 *   [11]    Dest Mode       目标寻址模式（0 = 物理 APIC ID，1 = 逻辑目标掩码）
 *   [12]    Delivery Status 投递状态（只读：0 = Idle，1 = Send Pending）
 *   [13]    Pin Polarity    引脚极性（0 = 高电平有效，1 = 低电平有效）
 *   [14]    Remote IRR      远程 IRR 状态（只读，仅电平触发模式有效）
 *   [15]    Trigger Mode    触发方式（0 = 边沿触发 Edge，1 = 电平触发 Level）
 *   [16]    Interrupt Mask  屏蔽位（0 = 允许投递，1 = 屏蔽该引脚中断）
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

/* 投递模式（Delivery Mode, Bit [10:8]） */
#define IOAPIC_DELIV_FIXED              0U /* 固定投递到目标 APIC */
#define IOAPIC_DELIV_LOWEST             1U /* 投递到最低优先级处理器 */
#define IOAPIC_DELIV_SMI                2U /* 系统管理中断（向量必须为 0） */
#define IOAPIC_DELIV_NMI                4U /* 不可屏蔽中断（忽略向量号） */
#define IOAPIC_DELIV_INIT               5U /* INIT 信号 */
#define IOAPIC_DELIV_EXTINT             7U /* 兼容外部 8259A 中断 */

/* 目标模式（Destination Mode, Bit [11]） */
#define IOAPIC_DEST_PHYSICAL            0U /* 物理模式：Destination 为目标 LAPIC ID */
#define IOAPIC_DEST_LOGICAL             1U /* 逻辑模式：Destination 为逻辑目标掩码 */

/* 引脚极性（Pin Polarity, Bit [13]） */
#define IOAPIC_POLARITY_HIGH            0U /* 高电平 / 上升沿有效 */
#define IOAPIC_POLARITY_LOW             1U /* 低电平 / 下降沿有效 */

/* 触发模式（Trigger Mode, Bit [15]） */
#define IOAPIC_TRIGGER_EDGE             0U /* 边沿触发（Edge） */
#define IOAPIC_TRIGGER_LEVEL            1U /* 电平触发（Level） */

/* 屏蔽状态（Interrupt Mask, Bit [16]） */
#define IOAPIC_UNMASKED                 0U /* 解除屏蔽，允许投递 */
#define IOAPIC_MASKED                   1U /* 屏蔽该引脚中断 */

/* -------------------- 1.3 高低 32 位拆分与拼接宏 -------------------- */

/** 提取 RTE 低 32 位（写入 0x10 + 2 * pin） */
#define IOAPIC_RTE_LOW(rte) \
    ((uint32)((uint64)(rte) & 0xFFFFFFFFULL))

/** 提取 RTE 高 32 位（写入 0x10 + 2 * pin + 1） */
#define IOAPIC_RTE_HIGH(rte) \
    ((uint32)(((uint64)(rte) >> 32) & 0xFFFFFFFFULL))

/** 由高低 32 位拼装完整 64 位 RTE */
#define IOAPIC_RTE_FROM_DWORDS(low, high) \
    ((ioapic_rte_t)(((uint64)(uint32)(high) << 32) | (uint64)(uint32)(low)))

/* -------------------- 1.4 字段编码宏（可按位或自由组合） -------------------- */

#define IOAPIC_RTE_ENCODE_VECTOR(v)     (((uint64)(v) & IOAPIC_RTE_VECTOR_RAW_MASK)     << IOAPIC_RTE_VECTOR_SHIFT)
#define IOAPIC_RTE_ENCODE_DELIV_MODE(v) (((uint64)(v) & IOAPIC_RTE_DELIV_MODE_RAW_MASK) << IOAPIC_RTE_DELIV_MODE_SHIFT)
#define IOAPIC_RTE_ENCODE_DEST_MODE(v)  (((uint64)(v) & IOAPIC_RTE_DEST_MODE_RAW_MASK)  << IOAPIC_RTE_DEST_MODE_SHIFT)
#define IOAPIC_RTE_ENCODE_POLARITY(v)   (((uint64)(v) & IOAPIC_RTE_POLARITY_RAW_MASK)   << IOAPIC_RTE_POLARITY_SHIFT)
#define IOAPIC_RTE_ENCODE_TRIGGER(v)    (((uint64)(v) & IOAPIC_RTE_TRIGGER_RAW_MASK)    << IOAPIC_RTE_TRIGGER_SHIFT)
#define IOAPIC_RTE_ENCODE_MASK(v)       (((uint64)(v) & IOAPIC_RTE_MASK_RAW_MASK)       << IOAPIC_RTE_MASK_SHIFT)
#define IOAPIC_RTE_ENCODE_DEST(v)       (((uint64)(v) & IOAPIC_RTE_DEST_RAW_MASK)       << IOAPIC_RTE_DEST_SHIFT)

/* -------------------- 1.5 字段读取宏（GET） -------------------- */

#define IOAPIC_RTE_GET_VECTOR(rte)      ((uint8)(((uint64)(rte) >> IOAPIC_RTE_VECTOR_SHIFT)     & IOAPIC_RTE_VECTOR_RAW_MASK))
#define IOAPIC_RTE_GET_DELIV_MODE(rte)  ((uint8)(((uint64)(rte) >> IOAPIC_RTE_DELIV_MODE_SHIFT) & IOAPIC_RTE_DELIV_MODE_RAW_MASK))
#define IOAPIC_RTE_GET_DEST_MODE(rte)   ((uint8)(((uint64)(rte) >> IOAPIC_RTE_DEST_MODE_SHIFT)  & IOAPIC_RTE_DEST_MODE_RAW_MASK))
#define IOAPIC_RTE_GET_DELIV_STAT(rte)  ((uint8)(((uint64)(rte) >> IOAPIC_RTE_DELIV_STAT_SHIFT) & IOAPIC_RTE_DELIV_STAT_RAW_MASK))
#define IOAPIC_RTE_GET_POLARITY(rte)    ((uint8)(((uint64)(rte) >> IOAPIC_RTE_POLARITY_SHIFT)   & IOAPIC_RTE_POLARITY_RAW_MASK))
#define IOAPIC_RTE_GET_REMOTE_IRR(rte)  ((uint8)(((uint64)(rte) >> IOAPIC_RTE_REMOTE_IRR_SHIFT) & IOAPIC_RTE_REMOTE_IRR_RAW_MASK))
#define IOAPIC_RTE_GET_TRIGGER(rte)     ((uint8)(((uint64)(rte) >> IOAPIC_RTE_TRIGGER_SHIFT)    & IOAPIC_RTE_TRIGGER_RAW_MASK))
#define IOAPIC_RTE_GET_MASK(rte)        ((uint8)(((uint64)(rte) >> IOAPIC_RTE_MASK_SHIFT)       & IOAPIC_RTE_MASK_RAW_MASK))
#define IOAPIC_RTE_GET_DEST(rte)        ((uint8)(((uint64)(rte) >> IOAPIC_RTE_DEST_SHIFT)       & IOAPIC_RTE_DEST_RAW_MASK))

/* -------------------- 1.6 字段原地修改宏（SET） -------------------- */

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

/* -------------------- 1.7 一站式 RTE 构造宏 -------------------- */

/**
 * @brief 一次性构造完整的 64 位 IOAPIC RTE（保留位与只读位自动置 0）
 */
#define IOAPIC_RTE_MAKE(vector, deliv_mode, dest_mode, polarity, trigger, mask, dest) \
    ((ioapic_rte_t)(IOAPIC_RTE_ENCODE_VECTOR(vector)         | \
                    IOAPIC_RTE_ENCODE_DELIV_MODE(deliv_mode) | \
                    IOAPIC_RTE_ENCODE_DEST_MODE(dest_mode)   | \
                    IOAPIC_RTE_ENCODE_POLARITY(polarity)     | \
                    IOAPIC_RTE_ENCODE_TRIGGER(trigger)       | \
                    IOAPIC_RTE_ENCODE_MASK(mask)             | \
                    IOAPIC_RTE_ENCODE_DEST(dest)))

/* =========================================================================
 * 2. IOAPIC 内部寄存器索引、常量与 MMIO 寄存器映射结构
 * ========================================================================= */

/* IOAPIC 间接寻址内部寄存器偏移（写入 IOREGSEL） */
#define IOAPIC_REG_ID           0x00U /* IOAPIC ID 寄存器（Bit [27:24]） */
#define IOAPIC_REG_VER          0x01U /* 版本与最大引脚数寄存器（[7:0]=Ver, [23:16]=MRE） */
#define IOAPIC_REG_ARB          0x02U /* 仲裁 ID 寄存器 */
#define IOAPIC_REG_REDTBL_BASE  0x10U /* 重定向表起始索引（pin 对应 0x10 + 2*pin 与 +1） */

/* 支持 MMIO 定向 EOI 寄存器（偏移 0x40）的最低 IOAPIC 硬件版本号 */
#define IOAPIC_VER_EOI_MIN      0x20U

/* MADT MPS INTI Flags（用于按需解析 ISO 的极性与触发模式） */
#define MADT_INTI_POLARITY_MASK 0x0003U /* Bit [1:0]: 00=默认, 01=高电平, 11=低电平 */
#define MADT_INTI_POLARITY_HIGH 0x0001U
#define MADT_INTI_POLARITY_LOW  0x0003U
#define MADT_INTI_TRIGGER_MASK  0x000CU /* Bit [3:2]: 00=默认, 01=边沿, 11=电平 */
#define MADT_INTI_TRIGGER_EDGE  0x0004U
#define MADT_INTI_TRIGGER_LEVEL 0x000CU

/**
 * @brief IOAPIC MMIO 寄存器窗口（所有硬件寄存器均标记 volatile，杜绝编译器优化/重排）
 */
typedef struct {
    volatile uint32 reg_sel;       /* 偏移 0x00：IOREGSEL 索引寄存器 */
    uint32          reserved1[3];  /* 偏移 0x04..0x0C：保留填充 */
    volatile uint32 reg_win;       /* 偏移 0x10：IOWIN    数据窗口寄存器 */
    uint32          reserved2[11]; /* 偏移 0x14..0x3C：保留填充 */
    volatile uint32 reg_eoi;       /* 偏移 0x40：EOIR     定向 EOI 寄存器（Ver >= 0x20） */
} __attribute__((packed)) ioapic_hw_res_t;

/* 编译期硬件布局防线 */
_Static_assert(sizeof(ioapic_rte_t) == 8U, "ioapic_rte_t must be 64-bit");
_Static_assert(__builtin_offsetof(ioapic_hw_res_t, reg_sel) == 0x00U, "IOREGSEL offset mismatch");
_Static_assert(__builtin_offsetof(ioapic_hw_res_t, reg_win) == 0x10U, "IOWIN offset mismatch");
_Static_assert(__builtin_offsetof(ioapic_hw_res_t, reg_eoi) == 0x40U, "EOIR offset mismatch");

/* =========================================================================
 * 3. IOAPIC 软件设备描述符（尾部柔性数组）与极简全局拓扑结构
 * ========================================================================= */

/**
 * @brief 单个 IOAPIC 硬件控制器软件描述符（单次连续分配：设备头 + shadow_rtes[]）
 *
 * 内存布局：[ ioapic_device_t 头部 (32B) | shadow_rtes[0] | ... | shadow_rtes[max_intr_entries - 1] ]
 * 优势：
 *   - 天然适配多颗 IOAPIC 引脚数各不相同的硬件拓扑；
 *   - 与设备头一次连续 kzalloc 分配，缓存局部性更优，且彻底消灭 shadow_rtes 空指针降级分支；
 *   - 职责纯粹聚焦硬件寄存器控制与 S3 休眠镜像，引脚归属与生命周期由上层中断管理框架统一负责。
 */
typedef struct ioapic_device_t {
    uint64           phys_addr;        /* MMIO 物理基地址（通常为 0xFEC00000 起） */
    ioapic_hw_res_t *hw_res;           /* 经 io_remap 映射后的内核 MMIO 虚拟基址 */
    uint32           lock;             /* 单控制器 SMP + IRQ 并发自旋锁（保护间接寄存器与镜像原子性） */

    uint8            id;               /* ACPI MADT 中声明的 IOAPIC 硬件 ID */
    uint8            version;          /* 硬件版本号（来自 IOAPIC_REG_VER[7:0]） */
    uint16           max_intr_entries; /* 支持的最大中断引脚数（1 .. 256，使用 uint16 防止 256 溢出） */

    uint32           gsi_base;         /* 本控制器负责的起始全局系统中断号（GSI Base） */

    /**
     * 纯硬件镜像 RTE 尾部柔性数组（必须位于结构体末尾）：
     *   - 实际元素个数等于 max_intr_entries；
     *   - 仅存合法 64 位硬件 RTE，用于 Mask/Unmask 单次 MMIO 写加速与 S3 休眠唤醒全量回刷。
     */
    ioapic_rte_t     shadow_rtes[];
} ioapic_device_t;

/**
 * @brief 全局 IOAPIC 拓扑信息（极简纯芯片视图，ISO 路由改由 ACPI Pull 模式按需查询）
 */
typedef struct {
    ioapic_device_t **devices;      /* 动态分配的 IOAPIC 设备指针数组（支持各芯片变长柔性数组） */
    uint32            ioapic_count; /* 系统探测到的 IOAPIC 总数 */
} ioapic_info_t;

extern ioapic_info_t ioapic_info;

/* =========================================================================
 * 4. 底层无锁 MMIO 寄存器读写原语（调用方必须已持有 dev->lock 且关本地中断）
 * ========================================================================= */

/**
 * @brief 读取 IOAPIC 内部 32 位寄存器（无锁版本）
 *
 * IOAPIC 采用“索引寄存器 IOREGSEL + 数据窗口 IOWIN”两步间接访问机制，
 * 必须在关中断自旋锁保护下连续执行，防止多核并发或中断嵌套冲掉 reg_sel 索引。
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
 * 5. 对外 API 声明
 * ========================================================================= */

/** 扫描 ACPI MADT 构建全局 ioapic_info，单次连续分配设备与镜像数组并重置全部 IOAPIC */
void ioapic_init(void);

/** 依据 MADT PCAT_COMPAT 标志安全重映射并禁用传统双 8259A 与 8254 PIT */
void _8259A_8254_disable(void);

/** 纯硬件重置单个 IOAPIC（零内存分配/重映射）：将全部引脚写入安全屏蔽初始态 */
void ioapic_reset_device(ioapic_device_t *dev);

/** 深度休眠（S3）唤醒恢复单个 IOAPIC：将 shadow_rtes[] 全量回刷至断电复位后的硬件寄存器 */
void ioapic_resume_device(ioapic_device_t *dev);

/** 深度休眠（S3）全局唤醒恢复：重新禁用 8259A 并恢复全部 IOAPIC 的硬件重定向表 */
void ioapic_resume(void);

/** 根据全局系统中断号（GSI）反查归属的 IOAPIC 控制器及局部引脚号 */
ioapic_device_t *ioapic_find_by_gsi(uint32 gsi, uint8 *out_pin);

/** 按需直查 ACPI MADT ISO，解析传统 ISA IRQ（如 ACPI SCI）对应的最终 GSI、极性与触发模式 */
uint32 ioapic_isa_irq_to_gsi(uint8 isa_irq, uint8 *out_polarity, uint8 *out_trigger_mode);

/** 读取指定 IOAPIC 引脚的当前 64 位硬件 RTE（含实时只读状态位） */
ioapic_rte_t ioapic_read_rte(ioapic_device_t *dev, uint8 pin);

/** 原子安全写入指定 IOAPIC 引脚的 64 位 RTE（持锁先屏蔽再写高低 32 位，同步更新 shadow_rtes[]） */
void ioapic_write_rte(ioapic_device_t *dev, uint8 pin, ioapic_rte_t rte);

/** 屏蔽指定 IOAPIC 的单个引脚（直命中 shadow_rtes[] 单次 MMIO 写） */
void ioapic_mask_pin(ioapic_device_t *dev, uint8 pin);

/** 解除屏蔽指定 IOAPIC 的单个引脚（直命中 shadow_rtes[] 单次 MMIO 写） */
void ioapic_unmask_pin(ioapic_device_t *dev, uint8 pin);

/** 按全局 GSI 屏蔽中断 */
void ioapic_mask_gsi(uint32 gsi);

/** 按全局 GSI 解除屏蔽中断 */
void ioapic_unmask_gsi(uint32 gsi);

/** 按全局 GSI 配置路由 RTE（成功返回 0，未找到对应 IOAPIC 返回 -1） */
int32 ioapic_route_gsi(uint32 gsi, ioapic_rte_t rte);

/** 向支持定向 EOI（Ver >= 0x20）的 IOAPIC 写入 EOI 寄存器 */
void ioapic_eoi(ioapic_device_t *dev, uint8 vector);