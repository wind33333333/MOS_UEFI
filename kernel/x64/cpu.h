#pragma once
#include "moslib.h"


/* =========================================================================
 * CPU 拓扑与掩码常量定义
 * ========================================================================= */
#define CPU_INVALID_ID              0xFFFFFFFFU                     /* 无效逻辑核心号 / 无效 APIC ID 哨兵 */

/* 按给定核心数向上取整计算位图所需的 uint64 字数 */
#define CPUMASK_WORDS_FOR(nr_cpus)  (((uint32)(nr_cpus) + 63U) / 64U)

/* cpu_hw_t.flags 内部状态位 */
#define CPU_HW_FLAG_PRESENT         (1U << 0)       /* 开机时硬件已启用 (对应 MADT Bit 0: Enabled) */
#define CPU_HW_FLAG_ONLINE_CAPABLE  (1U << 1)       /* 支持运行期热插拔 (对应 MADT Bit 1: Online Capable) */
#define CPU_HW_FLAG_X2APIC          (1U << 2)       /* 来源包含 MADT Type 9 (32 位 x2APIC ID) */

/* =========================================================================
 * CPU 硬件拓扑描述符与全局拓扑结构
 * ========================================================================= */
typedef struct {
    uint32 apic_id;         /* 硬件 APIC / x2APIC ID */
    uint32 acpi_proc_id;    /* ACPI 处理器唯一 UID (用于 Type 0 / Type 9 去重与 NMI 绑定) */
    uint32 logical_id;      /* 内核连续逻辑编号 (0 恒为 BSP，范围 0 .. nr_possible_cpus - 1) */
    uint8  lint_nmi;        /* NMI 绑定的本地中断引脚 (0 = LINT0, 1 = LINT1, 0xFF = 未配置) */
    uint8  flags;           /* CPU_HW_FLAG_* 组合状态位 */
} cpu_core_t;

typedef struct {
    char8           manufacturer_name[13];  /* 厂商字符串 (如 "AuthenticAMD\0" / "GenuineIntel\0") */
    char8           model_name[49];         /* 处理器品牌型号字符串 */
    uint32          fundamental_mhz;        /* 标称基础主频 (MHz) */
    uint32          maximum_mhz;            /* 最大睿频 (MHz) */
    uint32          bus_mhz;                /* 总线基准频率 (MHz) */
}cpu_model_t;

typedef struct {
    cpu_core_t  *core;                   /* 动态硬件拓扑数组，长度严格由 nr_possible_cpus 决定 */
    uint32      *logicid_to_apicid;       /* 动态映射表：逻辑核号 -> 硬件 APIC ID */
    uint64      *possible_mask;           /* 动态位图：所有可能存在的 CPU (含热插拔预留核) */
    uint64      *present_mask;            /* 动态位图：开机时已启用的物理/虚拟 CPU */
    uint64      *online_mask;             /* 动态位图：当前已上线运行调度的 CPU */
    uint32      nr_possible_cpus;        /* 系统最大可能核心数 (Enabled + Online Capable) */
    uint32      nr_present_cpus;         /* 开机时已启用的物理/虚拟核心数 (仅统计 Enabled == 1) */
    uint32      nr_online_cpus;          /* 当前已完成初始化并在线运行的核心数 */
    cpu_model_t model;                  /* cpu型号信息 */
} cpu_info_t;

/*
 * 每核 Per-CPU 固定入口头（严格锚定在各核窗口偏移 0，总计 48 字节，单缓存行常驻）
 * 汇编偏移契约（前 4 个字段顺序严禁改动，须与 syscall / hwirq 汇编入口保持一致）：
 *   %gs:0x00 -> self
 *   %gs:0x08 -> hwirq_rsp_top
 *   %gs:0x10 -> kernel_rsp_top
 *   %gs:0x18 -> tmp_user_rsp
 */
typedef struct cpu_desc_t {
    /* --- 汇编热路径入口区 (0x00 .. 0x1F，32 B) --- */
    void                 *self;           /* +0x00: 自引用线性基址（快速从 %gs 还原常规指针） */
    uint64               hwirq_rsp_top;  /* +0x08: 硬件中断独立栈顶 */
    uint64               kernel_rsp_top; /* +0x10: 当前线程内核栈顶（与 tss.rsp0 同步） */
    uint64               tmp_user_rsp;   /* +0x18: SYSCALL 入口暂存用户态 RSP 的草稿槽 */

    /* --- 本核只读身份与拓扑标识区 (0x20 .. 0x2F，16 B，启动固化后只读) --- */
    uint32               logical_id;     /* +0x20: 内核逻辑编号（0 永远为 BSP） */
    uint32               apic_id;        /* +0x24: 硬件 APIC / x2APIC ID（发送 IPI 高频使用） */
    uint32               acpi_proc_id;   /* +0x28: ACPI 处理器 UID */
    uint32               nid;            /* +0x2C: 所属本地 NUMA Node ID */
    uint8                lint_nmi;       /* +0x2D: NMI 绑定的 LINT 引脚号 */
} cpu_desc_t;


extern cpu_info_t  cpu_info;
extern cpu_desc_t percpu_cpu_desc;


/* =========================================================================
 * 动态 CPU 位图操作内联辅助函数 (受 NULL 与 nr_possible_cpus 双重越界保护)
 * ========================================================================= */

/* 获取当前拓扑下每张动态位图包含的 uint64 字数 */
static inline uint32 cpumask_nr_words(void) {
    return CPUMASK_WORDS_FOR(cpu_info.nr_possible_cpus);
}

static inline void cpumask_set_cpu(uint64 *mask, uint32 cpu) {
    if (mask != NULL && cpu < cpu_info.nr_possible_cpus) {
        mask[cpu >> 6] |= (1ULL << (cpu & 63U));
    }
}

static inline void cpumask_clear_cpu(uint64 *mask, uint32 cpu) {
    if (mask != NULL && cpu < cpu_info.nr_possible_cpus) {
        mask[cpu >> 6] &= ~(1ULL << (cpu & 63U));
    }
}

static inline boolean cpumask_test_cpu(const uint64 *mask, uint32 cpu) {
    if (mask == NULL || cpu >= cpu_info.nr_possible_cpus) {
        return FALSE;
    }
    return ((mask[cpu >> 6] & (1ULL << (cpu & 63U))) != 0) ? TRUE : FALSE;
}

/* 原子标记指定逻辑核心上线 (供多核 AP 并发启动或热插拔上线时调用) */
static inline void cpu_mark_online(uint32 logical_id) {
    if (cpu_info.online_mask == NULL || logical_id >= cpu_info.nr_possible_cpus) {
        return;
    }
    uint64 bit = (1ULL << (logical_id & 63U));
    uint64 old = __atomic_fetch_or(&cpu_info.online_mask[logical_id >> 6], bit, __ATOMIC_SEQ_CST);
    if ((old & bit) == 0) {
        __atomic_add_fetch(&cpu_info.nr_online_cpus, 1, __ATOMIC_SEQ_CST);
    }
}

/* =========================================================================
 * 逻辑 ID <-> 硬件 APIC ID 互查接口 (全部基于动态表 cpu_topo.cpu_logicid_to_apicid)
 * ========================================================================= */

/* 逻辑核心号 -> 硬件 APIC ID (未初始化或越界返回 CPU_INVALID_ID) */
static inline uint32 cpu_lid_to_aid(uint32 lid) {
    if (cpu_info.logicid_to_apicid == NULL || lid >= cpu_info.nr_possible_cpus) {
        return CPU_INVALID_ID;
    }
    return cpu_info.logicid_to_apicid[lid];
}

/* 硬件 APIC ID -> 逻辑核心号 (未命中返回 CPU_INVALID_ID) */
static inline uint32 cpu_aid_to_lid(uint32 aid) {
    if (cpu_info.logicid_to_apicid == NULL) {
        return CPU_INVALID_ID;
    }
    for (uint32 i = 0; i < cpu_info.nr_possible_cpus; i++) {
        if (cpu_info.logicid_to_apicid[i] == aid) {
            return i;
        }
    }
    return CPU_INVALID_ID;
}


static inline uint64 asm_rdgsbase(void) {
    uint64 gsbase;
    __asm__ __volatile__(
        "rdgsbase %0 \n\t"
        : "=r"(gsbase)
        :
        : "cc"
    );
    return gsbase;
}

static inline void asm_wrgsbase(void *gsbase) {
    __asm__ __volatile__(
        "wrgsbase %0 \n\t"
        :
        : "r"(gsbase)
        : "cc"
    );
}

static inline void asm_swapgs(void) {
    __asm__ __volatile__(
        "swapgs \n\t"
        :
        :
        : "memory"
    );
}


/* 解析 ACPI MADT，统计三项核数并通过 memblock 动态分配全部拓扑与掩码数组 */
void parse_cpu_info(void);
void cpu_enable_feature(void);
void per_cpu_init(void);
void ap_init(void);
void ap_main(void);
