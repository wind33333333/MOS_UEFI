#pragma once
#include "../include/moslib.h"

#pragma pack(push, 1)

/* =========================================================================
 * 1. ACPI 标准通用表头与 GAS 通用地址结构
 * ========================================================================= */

/**
 * @brief 所有标准 ACPI 静态表（除 RSDP / FACS 外）共用的 36 字节标准表头
 */
typedef struct {
    uint32 signature;        /* 4 字节 ASCII 表签名（如 "XSDT" / "APIC" / "SRAT" / "HPET"） */
    uint32 length;           /* 整张表的总字节长度（含本 36 字节表头） */
    uint8  revision;         /* 表修订版本号 */
    uint8  checksum;         /* 全表所有字节求和的低 8 位必须为 0 */
    char8  oem_id[6];        /* OEM 厂商标识 */
    char8  oem_table_id[8];  /* OEM 表标识 */
    uint32 oem_revision;     /* OEM 修订版本号 */
    uint32 creator_id;       /* 生成工具厂商 ID */
    uint32 creator_revision; /* 生成工具修订版本号 */
} acpi_header_t;

/**
 * @brief ACPI 通用地址结构（Generic Address Structure, GAS，固定 12 字节）
 */
typedef struct {
    uint8  space_id;         /* 地址空间：0x00=MMIO, 0x01=IO Port, 0x02=PCI Config, 0x03=EC, 0x04=SMBus, 0x0A=FFH */
    uint8  bit_width;        /* 寄存器位宽（bit） */
    uint8  bit_offset;       /* 寄存器位偏移 */
    uint8  access_size;      /* 访问粒度：0=未定义, 1=Byte, 2=Word, 3=DWord, 4=QWord */
    uint64 address;          /* 64 位物理基地址或端口号 */
} acpi_generic_address_t;

/* =========================================================================
 * 2. 根索引表：RSDP & XSDT（物理地址统一使用 uint64，杜绝误解引用）
 * ========================================================================= */

/**
 * @brief ACPI 根目录指针（Root System Description Pointer，v1 为 20 B，v2+ 为 36 B）
 */
typedef struct {
    char8  signature[8];      /* 固定为 "RSD PTR " */
    uint8  checksum;          /* ACPI 1.0 前 20 字节校验和 */
    char8  oem_id[6];         /* OEM 标识 */
    uint8  revision;          /* 版本号：0 = ACPI 1.0，>= 2 = ACPI 2.0+（含 XSDT） */
    uint32 rsdt_address;      /* 32 位 RSDT 物理地址（旧版兼容） */

    /* ACPI 2.0+ 扩展字段 */
    uint32 length;            /* RSDP 总长度（通常为 36 字节） */
    uint64 xsdt_address;      /* 64 位 XSDT 物理地址（须经 pa_to_va 转换后访问） */
    uint8  extended_checksum; /* 整个 RSDP（length 字节）的扩展校验和 */
    uint8  reserved[3];       /* 保留字段，必须为 0 */
} rsdp_t;

/**
 * @brief ACPI 64 位扩展系统描述总目录（Extended System Description Table）
 */
typedef struct {
    acpi_header_t acpi_header; /* 标准 36 字节表头，签名 "XSDT" */
    uint64        entries[];   /* 指向其余一级 ACPI 表的 64 位物理地址数组 */
} xsdt_t;

/* =========================================================================
 * 3. 基础外设与总线表：MCFG & HPET
 * ========================================================================= */

/**
 * @brief MCFG 单个 PCIe ECAM 配置空间段描述符（固定 16 字节）
 */
typedef struct {
    uint64 base_address;     /* ECAM 配置空间物理基地址 */
    uint16 pci_segment;      /* PCIe 段号（Segment Group Number） */
    uint8  start_bus;        /* 起始总线号 */
    uint8  end_bus;          /* 结束总线号 */
    uint32 reserved;         /* 保留字段，必须为 0 */
} mcfg_entry_t;

/**
 * @brief MCFG 主表（44 字节固定头 + 定长 16 字节 mcfg_entry_t 数组）
 */
typedef struct {
    acpi_header_t acpi_header; /* 标准 36 字节表头 */
    uint64        reserved;    /* 8 字节保留字段，必须为 0 */
    mcfg_entry_t  entry[];     /* 定长 PCIe ECAM 段数组 */
} mcfg_t;

/**
 * @brief HPET 高精度事件定时器表（固定 56 字节）
 */
typedef struct {
    acpi_header_t          acpi_header;          /* 标准 36 字节表头 */
    uint32                 event_timer_block_id; /* 定时器块硬件 ID（含比较器数量与位宽） */
    acpi_generic_address_t acpi_generic_address; /* GAS 寄存器基址描述 */
    uint8                  hpet_number;          /* HPET 实例序号（0, 1, ...） */
    uint16                 minimum_tick;         /* 周期模式下最小安全 Tick 间隔 */
    uint8                  page_protection;      /* 页保护与 OEM 属性 */
} hpet_t;

/* =========================================================================
 * 4. 多核与中断拓扑表：MADT（签名 "APIC"，44 字节固定头 + 2 字节头变长子表）
 * ========================================================================= */

/**
 * @brief MADT 通用 2 字节子表头
 */
typedef struct {
    uint8 type;              /* 子表类型（MADT_TYPE_*） */
    uint8 length;            /* 当前子表总字节长度（含本 2 字节头） */
} madt_header_t;

/* MADT Local APIC / x2APIC 标志位掩码（ACPI 6.3+ 规范） */
#define MADT_LAPIC_FLAG_ENABLED         (1U << 0) /* Bit 0: 启动时已启用，可直接唤醒 */
#define MADT_LAPIC_FLAG_ONLINE_CAPABLE  (1U << 1) /* Bit 1: 启动未启用，但支持热插拔上线 */

/* 判定该 MADT CPU 条目是否为有效槽位（计入 nr_possible_cpus） */
#define MADT_LAPIC_IS_USABLE(flags) \
    (((flags) & (MADT_LAPIC_FLAG_ENABLED | MADT_LAPIC_FLAG_ONLINE_CAPABLE)) != 0U)

/**
 * @brief Type 0：Processor Local APIC（8 位 APIC ID，固定 8 字节）
 */
typedef struct {
    madt_header_t madt_header;
    uint8         processor_id; /* ACPI 处理器 ID */
    uint8         apic_id;      /* 8 位 Local APIC ID（0 .. 254） */
    uint32        flags;        /* Bit 0: Enabled；Bit 1: Online Capable */
} apic_entry_t;

/**
 * @brief Type 1：I/O APIC（固定 12 字节）
 */
typedef struct {
    madt_header_t madt_header;
    uint8         ioapic_id;                    /* I/O APIC 硬件 ID */
    uint8         reserved;                     /* 保留，为 0 */
    uint32        ioapic_address;               /* 32 位 MMIO 物理基地址 */
    uint32        global_system_interrupt_base; /* 起始全局系统中断号（GSI Base） */
} ioapic_entry_t;

/**
 * @brief Type 2：Interrupt Source Override（ISA 中断重定向，固定 10 字节）
 */
typedef struct {
    madt_header_t madt_header;
    uint8         bus_source;              /* 总线源（0 = ISA） */
    uint8         irq_source;              /* 原 ISA IRQ 号（0 .. 15） */
    uint32        global_system_interrupt; /* 重定向后的目标 GSI */
    uint16        flags;                   /* 极性与触发模式标志（MPS INTI Flags） */
} interrupt_source_override_entry_t;

/**
 * @brief Type 3：Non-Maskable Interrupt Source（固定 8 字节）
 */
typedef struct {
    madt_header_t madt_header;
    uint16        flags;            /* 触发模式与极性标志 */
    uint32        global_interrupt; /* 对应的全局系统中断号 */
} nmi_source_entry_t;

/**
 * @brief Type 4：Local APIC NMI（固定 6 字节）
 */
typedef struct {
    madt_header_t madt_header;
    uint8         apic_id; /* ACPI Processor UID（0xFF 表示全体处理器） */
    uint16        flags;   /* 极性与触发模式标志 */
    uint8         lint;    /* Local APIC LINT 引脚号（0 = LINT0，1 = LINT1） */
} apic_nmi_entry_t;

/**
 * @brief Type 5：Local APIC Address Override（64 位 LAPIC 基址覆盖，固定 12 字节）
 */
typedef struct {
    madt_header_t madt_header;
    uint16        reserved;     /* 保留，为 0 */
    uint64        apic_address; /* 64 位 Local APIC MMIO 物理基地址 */
} apic_address_override_entry_t;

/**
 * @brief Type 9：Processor Local x2APIC（32 位 x2APIC ID，固定 16 字节）
 */
typedef struct {
    madt_header_t madt_header;
    uint16        reserved;     /* 保留，为 0 */
    uint32        x2apic_id;    /* 32 位 x2APIC 硬件 ID */
    uint32        flags;        /* Bit 0: Enabled；Bit 1: Online Capable */
    uint32        processor_id; /* ACPI 处理器唯一 ID（_UID） */
} x2apic_entry_t;

/**
 * @brief Type 10：Local x2APIC NMI（固定 12 字节；注意 lint 为 uint8！）
 */
typedef struct {
    madt_header_t madt_header;
    uint16        flags;       /* 极性与触发模式标志 */
    uint32        x2apic_id;   /* ACPI 处理器唯一 ID（0xFFFFFFFF 表示全体处理器） */
    uint8         lint;        /* Local x2APIC LINT 引脚号（0 = LINT0，1 = LINT1） */
    uint8         reserved[3]; /* 保留字段，必须为 0 */
} x2apic_nmi_entry_t;

/**
 * @brief Type 13：Multiprocessor Wakeup（ACPI 6.4+ 邮箱唤醒结构，固定 16 字节）
 */
typedef struct {
    madt_header_t madt_header;
    uint16        mailbox_version; /* 唤醒邮箱协议版本（当前为 0） */
    uint32        reserved;        /* 保留字段，必须为 0 */
    uint64        mailbox_address; /* 64 位唤醒邮箱物理基地址 */
} multiprocessor_wakeup_entry_t;

/**
 * @brief MADT 主表（44 字节固定头 + 连续变长子表流）
 */
typedef struct {
    acpi_header_t acpi_header;        /* 标准 36 字节表头 */
    uint32        local_apic_address; /* 默认 32 位 Local APIC 物理基地址 */
    uint32        flags;              /* Bit 0: PCAT_COMPAT（存在双 8259A 需禁用） */
    madt_header_t entry[];            /* 变长 MADT 子表流起点 */
} madt_t;

/* =========================================================================
 * 5. NUMA 拓扑表：SRAT & SLIT
 * ========================================================================= */

/**
 * @brief SRAT 主表（48 字节固定头 + 2 字节头变长子表流）
 */
typedef struct {
    acpi_header_t header;         /* 标准 36 字节表头 */
    uint32        table_revision; /* 保留字段（规范要求为 1） */
    uint64        reserved;       /* 8 字节保留字段 */
} srat_t;

/**
 * @brief SRAT 通用 2 字节子表头
 */
typedef struct {
    uint8 type;   /* 0 = LAPIC, 1 = Memory, 2 = x2APIC */
    uint8 length; /* 当前子表总字节长度 */
} srat_entry_header_t;

/**
 * @brief SRAT Type 0：Local APIC 亲和性条目（固定 16 字节）
 */
typedef struct {
    srat_entry_header_t header;
    uint8               proximity_domain_lo;    /* 物理 Proximity Domain 低 8 位 */
    uint8               apic_id;                /* 8 位 Local APIC ID */
    uint32              flags;                  /* Bit 0: Enabled */
    uint8               local_sapic_eid;        /* SAPIC EID（x86 忽略） */
    uint8               proximity_domain_hi[3]; /* 物理 Proximity Domain 高 24 位 */
    uint32              clock_domain;           /* 时钟域 ID */
} srat_apic_t;

/**
 * @brief SRAT Type 1：物理内存区间亲和性条目（固定 40 字节）
 */
typedef struct {
    srat_entry_header_t header;
    uint32              proximity_domain; /* 归属物理 Proximity Domain */
    uint16              reserved1;
    uint64              base_addr;        /* 物理内存区间起始地址 */
    uint64              length;           /* 物理内存区间字节长度 */
    uint32              reserved2;
    uint32              flags;            /* Bit 0: Enabled; Bit 1: HotPluggable; Bit 2: NonVolatile */
    uint64              reserved3;
} srat_memory_t;

/**
 * @brief SRAT Type 2：x2APIC 亲和性条目（固定 24 字节）
 */
typedef struct {
    srat_entry_header_t header;
    uint16              reserved1;
    uint32              proximity_domain; /* 归属物理 Proximity Domain */
    uint32              x2apic_id;        /* 32 位 x2APIC ID */
    uint32              flags;            /* Bit 0: Enabled */
    uint32              clock_domain;     /* 时钟域 ID */
    uint32              reserved2;
} srat_x2apic_t;

/**
 * @brief SLIT 系统局部距离矩阵表（44 字节固定头 + N*N 单字节距离矩阵）
 */
typedef struct {
    acpi_header_t header;     /* 标准 36 字节表头 */
    uint64        localities; /* 物理 Proximity Domain 总数 N */
    uint8         entries[];  /* 大小 N * N 的相对访问延迟矩阵（本节点 = 10） */
} slit_t;

/* =========================================================================
 * 6. IOMMU 表：Intel VT-d (DMAR) & AMD-Vi (IVRS)
 * ========================================================================= */

/**
 * @brief Intel DMAR 主表（48 字节固定头 + 4 字节头 {u16 type, u16 len} 变长子表）
 */
typedef struct {
    acpi_header_t acpi_header;        /* 标准 36 字节表头 */
    uint8         host_address_width; /* 主机物理地址宽度 = 值 + 1 */
    uint8         flags;              /* Bit 0: INTR_REMAP; Bit 1: X2APIC_OPT_OUT; Bit 2: DMA_CTRL_PLATFORM */
    uint8         reserved[10];       /* 10 字节保留字段，必须为 0 */
} dmar_t;

/**
 * @brief DMAR 二级嵌套结构：Device Scope（DRHD / RMRR / ATSR 内部变长结构）
 */
typedef struct {
    uint8  type;           /* 0x01=PCI Endpoint, 0x02=PCI Sub-hierarchy, 0x03=IOAPIC, 0x04=HPET */
    uint8  length;         /* 当前 Device Scope 总长度（含尾部 Path 数组） */
    uint16 reserved;
    uint8  enumeration_id; /* IOAPIC ID 或 HPET 编号等 */
    uint8  start_bus;      /* 起始 PCI 总线号 */
    /* 后接变长 {uint8 device, uint8 function} Path 数组 */
} dmar_device_scope_t;

/**
 * @brief DMAR Type 0：DRHD（DMA Remapping Hardware Unit Definition）
 */
typedef struct {
    uint16 type;     /* 0x0000 */
    uint16 length;
    uint8  flags;    /* Bit 0: INCLUDE_PCI_ALL */
    uint8  reserved;
    uint16 segment;  /* PCIe 段号 */
    uint64 address;  /* IOMMU 寄存器物理基地址 */
} dmar_drhd_t;

/**
 * @brief DMAR Type 1：RMRR（Reserved Memory Region Reporting）
 */
typedef struct {
    uint16 type;         /* 0x0001 */
    uint16 length;
    uint16 reserved;
    uint16 segment;      /* PCIe 段号 */
    uint64 base_address; /* 保留内存起始物理地址 */
    uint64 end_address;  /* 保留内存结束物理地址（包含） */
} dmar_rmrr_t;

/**
 * @brief DMAR Type 2：ATSR（Root Port ATS Capability Reporting）
 */
typedef struct {
    uint16 type;     /* 0x0002 */
    uint16 length;
    uint8  flags;    /* Bit 0: ALL_PORTS */
    uint8  reserved;
    uint16 segment;  /* PCIe 段号 */
} dmar_atsr_t;

/**
 * @brief DMAR Type 3：RHSA（Remapping Hardware Static Affinity，固定 20 字节）
 */
typedef struct {
    uint16 type;             /* 0x0003 */
    uint16 length;           /* 20 */
    uint32 reserved;
    uint64 reg_base_addr;    /* 对应 DRHD 的 IOMMU 寄存器基地址 */
    uint32 proximity_domain; /* 归属 NUMA 物理节点 ID */
} dmar_rhsa_t;

/**
 * @brief DMAR Type 4：ANDD（ACPI Name-space Device Declaration）
 */
typedef struct {
    uint16 type;               /* 0x0004 */
    uint16 length;
    uint8  reserved[3];
    uint8  acpi_device_number; /* 设备编号 */
    char8  object_name[];      /* 以 NUL 结尾的 ACPI 命名空间对象路径 */
} dmar_andd_t;

/**
 * @brief AMD IVRS 主表（48 字节固定头 + 4 字节头 {u8 type, u8 flags, u16 len} 变长子表）
 */
typedef struct {
    acpi_header_t header;   /* 标准 36 字节表头 */
    uint32        iv_info;  /* IOMMU 全局能力信息 */
    uint64        reserved; /* 8 字节保留字段（规范要求为 0，首条子表紧跟偏移 48 B） */
} ivrs_t;

/**
 * @brief AMD IVHD 子表（Type 0x10，固定头 24 字节，后接变长 Device Entries）
 */
typedef struct {
    uint8  type;               /* 0x10 */
    uint8  flags;              /* 功能标志 */
    uint16 length;             /* 子表总长度 */
    uint16 device_id;          /* IOMMU 自身的 PCIe BDF */
    uint16 capability_offset;  /* PCI 配置空间 IOMMU Capability 偏移 */
    uint64 iommu_base;         /* IOMMU 寄存器物理基地址 */
    uint16 segment;            /* PCIe 段号 */
    uint16 iommu_info;         /* 中断号与单元 ID 信息 */
    uint32 iommu_feature_info; /* IOMMU 硬件特性字 */
} ivrs_ivhd_t;

/**
 * @brief AMD IVHD 扩展子表（Type 0x11 / 0x40，固定头 40 字节，后接变长 Device Entries）
 */
typedef struct {
    uint8  type;               /* 0x11 或 0x40 */
    uint8  flags;              /* 功能标志 */
    uint16 length;             /* 子表总长度 */
    uint16 device_id;          /* IOMMU 自身的 PCIe BDF */
    uint16 capability_offset;  /* PCI 配置空间 Capability 偏移 */
    uint64 iommu_base;         /* IOMMU 寄存器物理基地址 */
    uint16 segment;            /* PCIe 段号 */
    uint16 iommu_info;         /* 中断号与单元 ID 信息 */
    uint32 iommu_attributes;   /* 性能计数器与属性 */
    uint64 efr_image;          /* Extended Feature Register 镜像 */
    uint64 efr_image2;         /* Extended Feature Register 2 镜像（Type 0x11 为保留 0） */
} ivrs_ivhd_ext_t;

/**
 * @brief AMD IVMD 保留内存子表（Type 0x20 .. 0x22，固定 32 字节）
 */
typedef struct {
    uint8  type;           /* 0x20 / 0x21 / 0x22 */
    uint8  flags;          /* 内存访问权限标志 */
    uint16 length;         /* 32 */
    uint16 device_id;      /* 设备 BDF（0x20 为 0） */
    uint16 auxiliary_data; /* 辅助数据或结束 BDF */
    uint64 reserved;
    uint64 base_address;   /* 保留内存起始物理地址 */
    uint64 mem_length;     /* 保留内存字节长度 */
} ivrs_ivmd_t;

#pragma pack(pop)

/* =========================================================================
 * 7. 编译期硬件结构体尺寸防线（杜绝任何字段错位与对齐退化）
 * ========================================================================= */

_Static_assert(sizeof(acpi_header_t)                 == 36U, "acpi_header_t must be 36 bytes");
_Static_assert(sizeof(acpi_generic_address_t)        == 12U, "acpi_generic_address_t must be 12 bytes");
_Static_assert(sizeof(rsdp_t)                        == 36U, "rsdp_t must be 36 bytes");
_Static_assert(sizeof(madt_t)                        == 44U, "madt_t fixed header must be 44 bytes");
_Static_assert(sizeof(x2apic_nmi_entry_t)            == 12U, "x2apic_nmi_entry_t must be 12 bytes");
_Static_assert(sizeof(multiprocessor_wakeup_entry_t) == 16U, "multiprocessor_wakeup_entry_t must be 16 bytes");
_Static_assert(sizeof(srat_t)                        == 48U, "srat_t fixed header must be 48 bytes");
_Static_assert(sizeof(mcfg_t)                        == 44U, "mcfg_t fixed header must be 44 bytes");
_Static_assert(sizeof(mcfg_entry_t)                  == 16U, "mcfg_entry_t must be 16 bytes");
_Static_assert(sizeof(dmar_t)                        == 48U, "dmar_t fixed header must be 48 bytes");
_Static_assert(sizeof(ivrs_t)                        == 48U, "ivrs_t fixed header must be 48 bytes");
_Static_assert(sizeof(ivrs_ivhd_t)                   == 24U, "ivrs_ivhd_t fixed header must be 24 bytes");
_Static_assert(sizeof(ivrs_ivhd_ext_t)               == 40U, "ivrs_ivhd_ext_t fixed header must be 40 bytes");

/* =========================================================================
 * 8. ACPI 4 字节签名宏与子表类型常量
 * ========================================================================= */

/* 编译期将 4 个 ASCII 字符打包为小端序 32 位整数 */
#define ACPI_MAKE_SIG(a, b, c, d) \
    (((uint32)(a) << 0) | ((uint32)(b) << 8) | ((uint32)(c) << 16) | ((uint32)(d) << 24))

/* 核心与电源管理表 */
#define ACPI_SIG_XSDT            ACPI_MAKE_SIG('X', 'S', 'D', 'T') /* 64 位扩展系统描述总目录 */
#define ACPI_SIG_FACP            ACPI_MAKE_SIG('F', 'A', 'C', 'P') /* FADT：电源管理中枢 */
#define ACPI_SIG_FACS            ACPI_MAKE_SIG('F', 'A', 'C', 'S') /* FACS：睡眠唤醒控制结构 */
#define ACPI_SIG_DSDT            ACPI_MAKE_SIG('D', 'S', 'D', 'T') /* DSDT：主 AML 字节码表 */
#define ACPI_SIG_SSDT            ACPI_MAKE_SIG('S', 'S', 'D', 'T') /* SSDT：辅助 AML 字节码表 */

/* 多核、中断与 NUMA 拓扑表 */
#define ACPI_SIG_APIC            ACPI_MAKE_SIG('A', 'P', 'I', 'C') /* MADT：CPU 与中断拓扑 */
#define ACPI_SIG_SRAT            ACPI_MAKE_SIG('S', 'R', 'A', 'T') /* SRAT：NUMA 亲和性表 */
#define ACPI_SIG_SLIT            ACPI_MAKE_SIG('S', 'L', 'I', 'T') /* SLIT：NUMA 节点距离矩阵 */

/* 基础外设、总线与 IOMMU 表 */
#define ACPI_SIG_HPET            ACPI_MAKE_SIG('H', 'P', 'E', 'T') /* HPET：高精度事件定时器 */
#define ACPI_SIG_MCFG            ACPI_MAKE_SIG('M', 'C', 'F', 'G') /* MCFG：PCIe ECAM 基址 */
#define ACPI_SIG_DMAR            ACPI_MAKE_SIG('D', 'M', 'A', 'R') /* Intel VT-d IOMMU */
#define ACPI_SIG_IVRS            ACPI_MAKE_SIG('I', 'V', 'R', 'S') /* AMD-Vi IOMMU */
#define ACPI_SIG_SPCR            ACPI_MAKE_SIG('S', 'P', 'C', 'R') /* 串口控制台重定向 */
#define ACPI_SIG_WAET            ACPI_MAKE_SIG('W', 'A', 'E', 'T') /* 虚拟化定时器优化提示 */

/* 固件与安全杂项表 */
#define ACPI_SIG_BGRT            ACPI_MAKE_SIG('B', 'G', 'R', 'T') /* 启动图形 Logo 资源表 */
#define ACPI_SIG_TPM2            ACPI_MAKE_SIG('T', 'P', 'M', '2') /* TPM 2.0 安全模块 */
#define ACPI_SIG_ECDT            ACPI_MAKE_SIG('E', 'C', 'D', 'T') /* 嵌入式控制器表 */

/* 通用子表通配符（32 位，避免与 8 位/16 位合法 type 冲突） */
#define ACPI_SUBTABLE_TYPE_ANY   0xFFFFFFFFU

/* MADT 子表类型常量 */
#define MADT_TYPE_LAPIC          0U
#define MADT_TYPE_IOAPIC         1U
#define MADT_TYPE_ISO            2U
#define MADT_TYPE_NMI_SRC        3U
#define MADT_TYPE_LAPIC_NMI      4U
#define MADT_TYPE_LAPIC_ADDR_OVR 5U
#define MADT_TYPE_X2APIC         9U
#define MADT_TYPE_X2APIC_NMI     10U
#define MADT_TYPE_MP_WAKEUP      13U

/* SRAT 子表类型常量 */
#define SRAT_TYPE_LAPIC          0U
#define SRAT_TYPE_MEMORY         1U
#define SRAT_TYPE_X2APIC         2U

/* DMAR 子表类型常量 */
#define DMAR_TYPE_DRHD           0U
#define DMAR_TYPE_RMRR           1U
#define DMAR_TYPE_ATSR           2U
#define DMAR_TYPE_RHSA           3U
#define DMAR_TYPE_ANDD           4U

/* =========================================================================
 * 9. 对外 API 声明
 * ========================================================================= */

/** 启动早期固化并一次性校验 XSDT 及全部一级静态表，同时预热子表根指针缓存 */
void acpi_init(void);

/** 内部协同钩子：由 acpi_init() 调用，预热 g_acpi_subtable_meta 对应的一级表缓存 */
void acpi_subtable_cache_init(void);

/** 计算任意 ACPI 表的 8 位校验和（全表字节和低 8 位为 0 返回 TRUE） */
boolean acpi_verify_checksum(const void *table, uint32 length);

/** 按 4 字节签名与序号按需查找一级 ACPI 静态表（零动态分配，不重复算校验和） */
void *acpi_get_table(uint32 signature, uint32 index);

/**
 * @brief 通用 ACPI 子表游标推进接口（O(1) 命中缓存主表，自动校验截断条目）
 *
 * @param signature     主表 4 字节签名（如 ACPI_SIG_APIC / ACPI_SIG_SRAT / ACPI_SIG_MCFG）
 * @param type          目标子表类型（传 ACPI_SUBTABLE_TYPE_ANY 遍历全部子表）
 * @param min_elem_size 期望读取的结构体最小字节数（通常为 sizeof(elem_type)，拦截损坏截断条目）
 * @param prev          上一次返回的子表指针（首次传 NULL 从头开始）
 * @return const void*  下一个合法且匹配的子表只读指针，结束或主表不存在返回 NULL
 */
const void *acpi_subtable_next(uint32 signature, uint32 type,
                               uint32 min_elem_size, const void *prev);

/**
 * @brief 通用强类型子表遍历宏：自动穿透主表、校验最小结构体长度并完成指针强转
 */
#define ACPI_FOR_EACH_SUBTABLE(sig, type, elem_type, var) \
    for (const elem_type *(var) = (const elem_type *)acpi_subtable_next( \
             (sig), (type), (uint32)sizeof(elem_type), NULL); \
         (var) != NULL; \
         (var) = (const elem_type *)acpi_subtable_next( \
             (sig), (type), (uint32)sizeof(elem_type), (var)))