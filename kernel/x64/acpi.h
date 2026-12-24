#pragma once
#include "../include/moslib.h"

#pragma pack(push,1)

/* 通用变长子表通配符（遍历主表内全部子表条目） */
#define ACPI_SUBTABLE_TYPE_ANY   0xFFU

//region acpi通用头
typedef struct {
    uint32 signature;        // 表的签名，例如 "XSDT" "ACPI" "HPET" "MCFG"
    uint32 length;             // 表的总长度，包括头部
    uint8 revision;            // 表的修订版本
    uint8 checksum;            // 校验和，所有字节的和应为 0
    char8 oem_id[6];           // OEM 标识符
    char8 oem_table_id[8];     // OEM 表标识符
    uint32 oem_revision;       // OEM 表修订版本
    uint32 creator_id;         // 创建者的标识符
    uint32 creator_revision;   // 创建者的修订版本
} acpi_header_t;
//endregion

//region GAS通用地址结构
typedef struct{
    uint8  space_id;         // 地址空间类型 0x00=系统内存空间 0x01=I/O端口空间 /0x02=PCI配置空间  /0x03=嵌入式控制器空间（EC）/0x04=SMBus /0x07=CMOS /0x0A=固件控制器（Functional Fixed Hardware）
    uint8  bit_width;        // 寄存器宽度（以位为单位）
    uint8  bit_offset;       // 位偏移
    uint8  access_size;      // 访问大小
    uint64 address;         // 基地址
} acpi_generic_address_t ;
//endregion

//region mcfg表
typedef struct {
    uint64              base_address;        // ECAM配置空间基地址
    uint16              pci_segment;         // PCIe 段号
    uint8               start_bus;           // 起始总线号
    uint8               end_bus;             // 结束总线号
    uint32              reserved;            // 保留字段，通常为 0
} mcfg_entry_t;

typedef struct {
    acpi_header_t   acpi_header;                 // 标准 ACPI 表头（36 字节）
    uint64          reserved;                    // 保留字段（8 字节），应为 0
    mcfg_entry_t    entry[];                     // PCIe 配置空间的区域描述符列表
} mcfg_t;
//endregion

//region hpet表
typedef struct {
    acpi_header_t               acpi_header;                 // 标准 ACPI 表头
    uint32                      event_timer_block_id;        // 定时器块的 ID
    acpi_generic_address_t         acpi_generic_adderss;        // GAS通用地址结构
    uint8                       hpet_number;                 // HPET 的编号
    uint16                      minimum_tick;                // HPET 支持的最小时间间隔
    uint8                       page_protection;             // 页保护属性
} hpett_t;
//endregion

//region madt表
// 通用madt头
typedef struct{
    uint8 type;             // 类型
    uint8 length;           // 长度
} madt_header_t;

// =========================================================================
// MADT Local APIC / x2APIC 标志位掩码定义 (ACPI 6.3+ 规范)
// =========================================================================
#define MADT_LAPIC_FLAG_ENABLED         (1U << 0)   // Bit 0: 启动时处理器已启用
#define MADT_LAPIC_FLAG_ONLINE_CAPABLE  (1U << 1)   // Bit 1: 启动时未启用，但支持运行期热插拔上线

// 判定该 MADT 条目是否为有效 CPU 槽位 (用于统计 nr_possible_cpus)
#define MADT_LAPIC_IS_USABLE(flags) \
    (((flags) & (MADT_LAPIC_FLAG_ENABLED | MADT_LAPIC_FLAG_ONLINE_CAPABLE)) != 0)

/* MADT 子表条目类型常量（补全其余常用条目，消除魔法数字） */
#define MADT_TYPE_LAPIC          0U     /* Processor Local APIC (8 位 APIC ID) */
#define MADT_TYPE_IOAPIC         1U     /* I/O APIC */
#define MADT_TYPE_ISO            2U     /* Interrupt Source Override (ISA 中断重定向) */
#define MADT_TYPE_NMI_SRC        3U     /* Non-Maskable Interrupt Source */
#define MADT_TYPE_LAPIC_NMI      4U     /* Local APIC NMI */
#define MADT_TYPE_LAPIC_ADDR_OVR 5U     /* Local APIC Address Override (64 位基址) */
#define MADT_TYPE_X2APIC         9U     /* Processor Local x2APIC (32 位 APIC ID) */
#define MADT_TYPE_X2APIC_NMI     10U    /* Local x2APIC NMI */
#define MADT_TYPE_MP_WAKEUP      13U    /* Multiprocessor Wakeup Mailbox */
#define ACPI_MADT_TYPE_ANY       ACPI_SUBTABLE_TYPE_ANY /* 通用变长子表通配符（遍历主表内全部子表条目） */


typedef struct {
    madt_header_t   madt_header;        // 类型 0：Processor Local APIC 条目，长度通常为 8 字节
    uint8           processor_id;       // ACPI 处理器 ID (对应 DSDT 中的 Processor 对象)
    uint8           apic_id;            // 8 位本地 APIC ID (仅支持 0 ~ 254)
    uint32          flags;              // 本地 APIC 标志位：
                                        //   Bit 0 (Enabled): 1 = 启动时已可用，SMP 阶段可直接发 SIPI 唤醒；
                                        //                    0 = 启动时未启用，需结合 Bit 1 判断是否有效
                                        //   Bit 1 (Online Capable, ACPI 6.3+):
                                        //                    仅当 Bit 0 == 0 时有效（Bit 0 == 1 时硬件通常置 0，OS 应忽略）：
                                        //                    1 = 支持运行期 CPU 热插拔，需预留 cpu_id 与 Per-CPU 槽位，但启动时不发 SIPI；
                                        //                    0 = 无效/屏蔽的占位条目，OS 解析时必须直接跳过忽略
                                        //   Bits 2..31:      保留位，必须为 0，解析时忽略
} apic_entry_t;

typedef struct {
    madt_header_t   madt_header;        // 类型 9：Processor Local x2APIC 条目，长度通常为 16 字节（支持 32 位 APIC ID）
    uint16          reserved;           // 保留字段，必须为 0
    uint32          x2apic_id;          // 32 位 x2APIC 硬件 ID
    uint32          flags;              // 本地 x2APIC 标志位（位布局与 Type 0 完全一致）：
                                        //   Bit 0 (Enabled): 1 = 启动时已可用，可直接唤醒；0 = 未启用，需检查 Bit 1
                                        //   Bit 1 (Online Capable, ACPI 6.3+):
                                        //                    当 Bit 0 == 0 时：1 = 支持热插拔上线（计入 nr_possible_cpus，暂不唤醒）；
                                        //                                      0 = 无效占位条目，直接丢弃
                                        //   Bits 2..31:      保留位，必须为 0，解析时忽略
    uint32          processor_id;       // ACPI 处理器唯一 ID (对应命名空间中 ACPI0007 设备的 _UID)
} x2apic_entry_t;

typedef struct {
    madt_header_t                   madt_header;                    // 类型，1 表示 IO APIC // 条目长度，通常为 12
    uint8                           ioapic_id;                      // IO APIC 的 ID
    uint8                           reserved;                       // 保留，通常为 0
    uint32                          ioapic_address;                 // IO APIC 的内存映射基地址
    uint32                          global_system_interrupt_base;   // 全局中断号基址
} ioapic_entry_t;

typedef struct {
    madt_header_t                   madt_header;                   // 类型，2 表示中断源重定向  条目长度，通常为 10
    uint8                           bus_source;                    // 总线源（通常为 0，表示 ISA 总线）
    uint8                           irq_source;                    // ISA IRQ 号（0-15）
    uint32                          global_system_interrupt;       // 重定向后的全局系统中断号
    uint16                          flags;                         // 中断标志（边沿/电平触发，高/低电平等）
} interrupt_source_override_entry_t;

typedef struct {
    madt_header_t                   madt_header;                   // 类型，3 不可屏蔽中断  条目长度，通常为 8 字节
    uint16                          flags;                         // 触发模式和极性标志
    uint32                          global_interrupt;              // 全局系统中断号
} nmi_source_entry_t;

typedef struct {
    madt_header_t                   madt_header;                   // 类型，4 表示 NMI 源  条目长度，通常为 6
    uint8                           apic_id;                       // ACPI 处理器 ID，0xFF 表示所有处理器
    uint16                          flags;                         // 标志位，表示触发模式和极性
    uint8                           lint;                          // LINT 引脚，表示使用 LINT0 或 LINT1
} apic_nmi_entry_t;

typedef struct {
    madt_header_t                   madt_header;               // 类型（5）长度（12）用于指定 64 位地址的本地 APIC（LAPIC）地址
    uint16                          reserved;                  // 保留字段（0）
    uint64                          apic_address;              // 64 位 LAPIC 地址
} apic_address_override_entry_t;


typedef struct {
    madt_header_t                   madt_header;              // 类型10,条目长度，通常为 12 字节 x2APIC 处理器的 NMI（非屏蔽中断）
    uint16                          flags;                    // 标志位，指示 NMI 的触发模式和极性
    uint32                          x2apic_id;                // 目标处理器的 ACPI 唯一 ID
    uint32                          lint;                     // 本地 APIC 的 LINT 输入引脚（LINT0 或 LINT1）
    uint8                           reserved[3];              // 保留字段，必须为 0
} x2apic_nmi_entry_t;

typedef struct {
    madt_header_t                   madt_header;              // 类型13 条目长度，通常为 12 字节 处理器系统中 唤醒逻辑
    uint16                          reserved;                 // 保留字段，必须为 0
    uint32                          mailbox_address;          // 唤醒邮箱的物理地址
    uint32                          reserved2;                // 保留字段，必须为 0
} multiprocessor_wakeup_entry_t;

typedef struct {
    acpi_header_t                    acpi_header;                    // 标准 ACPI 表头
    uint32                           local_apic_address;             // 本地 APIC 的物理地址
    uint32                           flags;                          // 标志，表示系统支持哪些 APIC 功能
    // 接下来的部分是可变长度的 APIC结构数组
    madt_header_t                    entry[];                        // APIC数组
} madt_t;
//endregion

//region xsdt表
typedef struct {
    acpi_header_t acpi_header;           // 标准 ACPI 表头
    acpi_header_t *apci_table[];         // 指向其他 ACPI 表的 64 位指针数组
}  xsdt_t;
//endregion

//region rsdp表
typedef struct {
    char8 signature[8];        // "RSD PTR "
    uint8 checksum;            // 校验和
    char8 oem_id[6];           // OEM 标识符
    uint8 revision;            // ACPI 版本号
    uint32 rsdt_address;       // RSDT 表（32 位地址）

    // ACPI 2.0 及以后版本的扩展
    uint32 length;               // 整个 RSDP 结构的长度
    xsdt_t* xsdt_address;        // XSDT 表（物理地址）
    uint8 extended_checksum;     // 扩展校验和，覆盖整个 RSDP 结构
    uint8 reserved[3];           // 保留字段，必须为 0
}  rsdp_t;
//endregion

//region srat表
// SRAT 主表
typedef struct {
    acpi_header_t header;      // 基础表头 (36 Bytes)
    uint32 table_revision;     // 必须为 1
    uint64 reserved;           // 保留位，共 8 字节
    // 这里紧接着就是各种子结构体 (Entry) 的数组
} srat_t;

// 子结构体通用头部
typedef struct {
    uint8 type;                // 0=LAPIC, 1=Memory, 2=x2APIC
    uint8 length;              // 该子结构体的总长度
}srat_entry_header_t;

#define SRAT_TYPE_LAPIC          0U     /* Local APIC 亲和性 */
#define SRAT_TYPE_MEMORY         1U     /* 物理内存区间亲和性 */
#define SRAT_TYPE_X2APIC         2U     /* Local x2APIC 亲和性 */
#define ACPI_SRAT_TYPE_ANY       ACPI_SUBTABLE_TYPE_ANY

// ==========================================================
// Type 0: CPU LAPIC 亲和性 (Length: 16 Bytes)
// ==========================================================
typedef struct {
    srat_entry_header_t header;
    uint8  proximity_domain_lo;// NUMA 节点 ID (低 8 位)
    uint8  apic_id;            // CPU 的 LAPIC ID
    uint32 flags;              // 标志位 (Bit 0: 1 表示启用)
    uint8  local_sapic_eid;
    uint8  proximity_domain_hi[3]; // NUMA 节点 ID (高 24 位)
    uint32 clock_domain;
}srat_apic_t;

// ==========================================================
// Type 1: 内存亲和性 (Length: 40 Bytes) - 🌟 注入 Memblock 的关键！
// ==========================================================
typedef struct {
    srat_entry_header_t header;
    uint32 proximity_domain;   // 归属的 NUMA 节点 ID
    uint16 reserved1;
    uint64 base_addr;       // 物理内存基址
    uint64 length;          // 内存长度
    uint32 reserved2;
    uint32 flags;              // 标志位 (Bit 0: 启用; Bit 1: 支持热插拔; Bit 2: 非易失性内存)
    uint64 reserved3;
}srat_memory_t;

// ==========================================================
// Type 2: CPU x2APIC 亲和性 (Length: 24 Bytes) - 用于多于 255 核心的系统
// ==========================================================
typedef struct {
    srat_entry_header_t header;
    uint16 reserved1;
    uint32 proximity_domain;   // 归属的 NUMA 节点 ID
    uint32 x2apic_id;          // CPU 的 x2APIC ID
    uint32 flags;              // 标志位 (Bit 0: 1 表示启用)
    uint32 clock_domain;
    uint32 reserved2;
} srat_x2apic_t;

//endregion

//region slit表

typedef struct {
    acpi_header_t header;      // 基础表头 (36 Bytes)
    uint64 localities;         // 系统中包含的 NUMA 节点总数 (N)

    // 紧随其后的是一个 uint8 类型的矩阵，大小为 localities * localities。
    // 在 C 语言中，我们通常用零长数组 (柔性数组) 来表示这种尾部数据：
    uint8 entries[];           // 距离权重矩阵
} slit_t;


//endregion


//region intel DMAR表
//DMAR主表
typedef struct {
    acpi_header_t   acpi_header;                 // 标准 ACPI 表头（36 字节
    /* DMAR特定字段 */
    uint8            host_address_width;         // 物理地址宽度 = 值 + 1（如39表示40位地址）
    uint8            flags;                      // 标志位：
    //   Bit 0: INTR_REMAP - 中断重映射支持
    //   Bit 1: X2APIC_OPT_OUT - X2APIC模式禁用
    //   Bit 2: DMA_CTRL_PLATFORM - 平台DMA控制
    uint8            reserved[10];               // 保留字段（必须为0）
    // 后面跟随子表（DRHD, RMRR, etc.)
}  dmar_t;

// Device Scope（DRHD/RMRR 中）
typedef struct {
    uint8       type;           // 0x01 (PCI Endpoint), 0x02 (Sub-hierarchy), etc.
    uint8       length;
    uint16      reserved;
    uint8       enumeration_id;
    uint8       bus;
    uint8       device;
    uint8       function;
    // 可变长度 Path 字段
}  dmar_device_scope_t;

// DRHD 子表
typedef struct {
    uint16                  type;          // 0x00
    uint16                  length;
    uint8                   flags;          // 位 0: INCLUDE_PCI_ALL
    uint8                   reserved;
    uint16                  segment;       // PCIe 段号
    uint64                  address;       // IOMMU 寄存器基地址
    // 后面跟随 dmar_device_scope_t
}  dmar_drhd_t;

// RMRR 子表（简化）
struct {
    uint16      type;          // 0x01
    uint16      length;
    uint16      reserved;
    uint16      segment;
    uint64      base_address;  // 保留内存区域起始地址
    uint64      end_address;   // 保留内存区域结束地址
    // 后面跟随 dmar_device_scope_t
}  dmar_rmrr_t;

// ATSR 子表
typedef struct {
    uint16      type;          // 0x02
    uint16      length;        // 子表长度
    uint8       flags;          // 位 0: ALL_PORTS
    uint8       reserved;       // 0
    uint16      segment;       // PCIe 段号
    // 后面跟随 Device Scope 数组
}  dmar_atsr_t;

// RHSA 子表
typedef struct {
    uint16      type;          // 0x03
    uint16      length;        // 16
    uint32      reserved;      // 0
    uint32      proximity_domain; // NUMA 节点 ID
    uint64      reg_base_addr; // IOMMU 寄存器基地址（匹配 DRHD 的 address）
}  dmar_rhsa_t;

// ANDD 子表
typedef struct {
    uint16       type;                // 0x04
    uint16       length;              // 子表长度
    uint8        reserved[3];         // 0
    uint8        device_name_length;  // 设备名称长度（包括 \0）
    char         device_name[];       // 可变长度，NUL 终止的 ACPI 设备名称
}  dmar_andd_t;

//endregion

//region amd IVRS表
// IVRS主表
typedef struct {
    acpi_header_t   header;
    uint32          info;          // 功能信息
    uint32          reserved;
    uint32          ivhd_offset;   // 第一个 IVHD 的偏移
    // 后面跟随子表（IVHD, IVMD）
}  ivrs_t;

// IVHD 子表（类型 0x10）
typedef struct {
    uint8       type;           // 0x10
    uint8       flags;          // 功能标志
    uint16      length;        // 子表长度
    uint16      device_id;     // IOMMU 设备的 BDF
    uint16      capability_offset; // 能力寄存器偏移
    uint64      iommu_base;    // IOMMU 寄存器基地址
    uint16      segment;       // PCIe 段号
    uint16      reserved;      // 保留
    // 后面跟随 Device Entries
}  ivrs_ivhd_t;

// IVHD 子表（类型 0x11，扩展）
typedef struct {
    uint8       type;           // 0x11
    uint8       flags;
    uint16      length;
    uint16      device_id;
    uint16      capability_offset;
    uint64      iommu_base;
    uint16      segment;
    uint32      info;          // 扩展功能信息
    uint32      efr;           // Extended Feature Register
    // 后面跟随 Device Entries
}  ivrs_ivhd_ext_t;

// Device Entry（简化）
typedef struct {
    uint8       type;           // 0x01 (Select), 0x02 (Start Range), 0x03 (End Range), etc.
    uint16      device_id;     // PCIe BDF
    uint8       additional_data; // 视类型而定
}  ivrs_device_entry;

// IVMD 子表（类型 0x20-0x22）
typedef struct {
    uint8       type;           // 0x20, 0x21, 0x22
    uint8       flags;          // 内存访问标志
    uint16      length;        // 子表长度
    uint16      device_id;     // 设备 BDF（0x20 为 0）
    uint16      auxiliary_data; // 辅助数据
    uint64      reserved;      // 保留
    uint64      base_address;  // 保留内存起始地址
    uint64      end_address;   // 保留内存结束地址
}  ivrs_ivmd_t;
//endregion
#pragma pack(pop)


// 🌟 魔法宏：将 4 个字符在编译期转化为 1 个小端序的 32 位无符号整数
#define ACPI_MAKE_SIG(a, b, c, d) \
    (((uint32)(a) << 0) | ((uint32)(b) << 8) | ((uint32)(c) << 16) | ((uint32)(d) << 24))

// =========================================================================
// 1. 核心与电源管理表 (Core & Power Management)
// =========================================================================
#define ACPI_SIG_FACP  ACPI_MAKE_SIG('F', 'A', 'C', 'P') // FADT：固件ACPI控制表 (电源管理核心)
#define ACPI_SIG_FACS  ACPI_MAKE_SIG('F', 'A', 'C', 'S') // FACS：固件ACPI控制结构 (睡眠唤醒)
#define ACPI_SIG_DSDT  ACPI_MAKE_SIG('D', 'S', 'D', 'T') // DSDT：主系统描述表 (AML字节码大本营)
#define ACPI_SIG_SSDT  ACPI_MAKE_SIG('S', 'S', 'D', 'T') // SSDT：辅助系统描述表 (动态设备, 通常有多个)

// =========================================================================
// 2. 多核与中断子系统 (Multicore & Interrupts)
// =========================================================================
#define ACPI_SIG_APIC  ACPI_MAKE_SIG('A', 'P', 'I', 'C') // MADT：多核APIC解析表 (极其重要)

// =========================================================================
// 3. 基础外设与总线 (Peripherals & Bus)
// =========================================================================
#define ACPI_SIG_HPET  ACPI_MAKE_SIG('H', 'P', 'E', 'T') // HPET：高精度事件定时器 (极其重要)
#define ACPI_SIG_MCFG  ACPI_MAKE_SIG('M', 'C', 'F', 'G') // MCFG：PCIe 配置空间基地址 (极其重要)
#define ACPI_SIG_SPCR  ACPI_MAKE_SIG('S', 'P', 'C', 'R') // SPCR：串口重定向表 (无显卡服务器调试必备)
#define ACPI_SIG_WAET  ACPI_MAKE_SIG('W', 'A', 'E', 'T') // WAET：Windows 动作优化表 (RTC/定时器相关)

// =========================================================================
// 4. 服务器与高级架构拓扑 (NUMA / Server)
// =========================================================================
#define ACPI_SIG_SRAT  ACPI_MAKE_SIG('S', 'R', 'A', 'T') // SRAT：系统资源亲和性表 (NUMA 节点划分)
#define ACPI_SIG_SLIT  ACPI_MAKE_SIG('S', 'L', 'I', 'T') // SLIT：系统局部距离信息表 (NUMA 节点延迟)

// =========================================================================
// 5. 杂项与新特性硬件 (Misc)
// =========================================================================
#define ACPI_SIG_BGRT  ACPI_MAKE_SIG('B', 'G', 'R', 'T') // BGRT：启动图形资源表 (主板开机Logo的内存地址)
#define ACPI_SIG_TPM2  ACPI_MAKE_SIG('T', 'P', 'M', '2') // TPM2：可信平台模块 2.0 表
#define ACPI_SIG_ECDT  ACPI_MAKE_SIG('E', 'C', 'D', 'T') // ECDT：嵌入式控制器表 (笔记本电池、风扇控制)




void acpi_init(void);
boolean acpi_verify_checksum(const void *table, uint32 length);
void* acpi_get_table(uint32 signature, uint32 index);


const void *acpi_subtable_u8_next(uint32 signature, uint32 header_size,uint8 type, const void *prev);

/**
 * @brief 游标式遍历 ACPI MADT 子表条目
 */
const madt_header_t *acpi_madt_next(uint8 type, const madt_header_t *prev) {
    return (const madt_header_t *)acpi_subtable_u8_next(
        ACPI_SIG_APIC, (uint32)sizeof(madt_t), type, prev);
}
/* 便捷遍历宏 */
#define ACPI_MADT_FOR_EACH(type, entry) \
for (const madt_header_t *(entry) = acpi_madt_next((type), NULL); \
(entry) != NULL; \
(entry) = acpi_madt_next((type), (entry)))

/**
 * @brief 游标式遍历 ACPI SRAT 子表条目
 */
const srat_entry_header_t *acpi_srat_next(uint8 type, const srat_entry_header_t *prev) {
    return (const srat_entry_header_t *)acpi_subtable_u8_next(
        ACPI_SIG_SRAT, (uint32)sizeof(srat_t), type, prev);
}

#define ACPI_SRAT_FOR_EACH(type, entry) \
for (const srat_entry_header_t *(entry) = acpi_srat_next((type), NULL); \
(entry) != NULL; \
(entry) = acpi_srat_next((type), (entry)))