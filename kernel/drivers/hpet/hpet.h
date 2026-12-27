#pragma once

#include "../../include/moslib.h"
#include "../time/time_core.h"

/* =========================================================================
 * 1. HPET 硬件寄存器位域常量与能力解码宏（Intel IA-PC HPET Spec 1.0a）
 * ========================================================================= */

/* 1 秒 = 10^15 飞秒（femtoseconds） */
#define HPET_FEMTOSECS_PER_SEC      1000000000000000ULL

/* 规范规定的最大允许计数周期：10^8 fs = 100 ns（对应最低频率 10 MHz） */
#define HPET_MAX_PERIOD_FS          100000000ULL

/* 规范规定的单颗 HPET 最大定时器通道数 */
#define HPET_MAX_TIMERS             32U

/* 影子缓存“空仓”哨兵值（表示当前无挂起闹钟，任何合法 target_ns 均小于该值） */
#define HPET_PROGRAMMED_NS_NONE     0xFFFFFFFFFFFFFFFFULL

/* 比较器防漏触发回读保护的最小安全步进下限（ticks），防止极低频虚拟环境下截断为 0 */
#define HPET_MIN_TICKS_FLOOR        16ULL

/* -------------------- 1.1 全局能力与 ID 寄存器 (0x000) -------------------- */

#define HPET_CAP_REV_ID(cap)        ((uint8)((cap) & 0xFFULL))
#define HPET_CAP_NUM_TIMERS(cap)    ((uint8)((((cap) >> 8) & 0x1FULL) + 1ULL))
#define HPET_CAP_COUNT_SIZE_64      (1ULL << 13) /* Bit 13: 1 = 主计数器支持 64 位 */
#define HPET_CAP_LEG_RT_CAP         (1ULL << 15) /* Bit 15: 1 = 支持 Legacy Replacement 路由 */
#define HPET_CAP_PERIOD_FS(cap)     ((uint32)((cap) >> 32)) /* [63:32]: 每 tick 飞秒数 */

/* -------------------- 1.2 全局配置寄存器 (0x010) -------------------- */

#define HPET_CFG_ENABLE             (1ULL << 0)  /* Bit 0: ENABLE_CNF，启动/暂停主计数器 */
#define HPET_CFG_LEGACY_RT          (1ULL << 1)  /* Bit 1: LEG_RT_CNF，接管传统 PIT(GSI2)/RTC(GSI8) */

/* -------------------- 1.3 定时器通道 N 配置与能力寄存器 (0x100 + 0x20*N) -------------------- */

#define HPET_TN_INT_TYPE_LEVEL      (1ULL << 1)  /* Bit 1: 0 = 边沿触发(Edge)，1 = 电平触发(Level) */
#define HPET_TN_INT_ENB_CNF         (1ULL << 2)  /* Bit 2: 1 = 允许该通道触发硬件中断 */
#define HPET_TN_TYPE_CNF            (1ULL << 3)  /* Bit 3: 0 = One-Shot 单次模式，1 = 周期模式 */
#define HPET_TN_PER_INT_CAP         (1ULL << 4)  /* Bit 4 (只读): 1 = 硬件支持周期模式 */
#define HPET_TN_SIZE_CAP_64         (1ULL << 5)  /* Bit 5 (只读): 1 = 比较器支持 64 位 */
#define HPET_TN_VAL_SET_CNF         (1ULL << 6)  /* Bit 6: 周期模式下允许直接写入累加器 */
#define HPET_TN_32MODE_CNF          (1ULL << 8)  /* Bit 8: 1 = 强制 32 位模式 */
#define HPET_TN_INT_ROUTE_SHIFT     9U           /* Bit [13:9]: IOAPIC 路由 GSI 编号 */
#define HPET_TN_INT_ROUTE_MASK      (0x1FULL << HPET_TN_INT_ROUTE_SHIFT)
#define HPET_TN_FSB_EN_CNF          (1ULL << 14) /* Bit 14: 1 = 启用 FSB/MSI 直连投递 */
#define HPET_TN_FSB_INT_DEL_CAP     (1ULL << 15) /* Bit 15 (只读): 1 = 硬件支持 FSB/MSI 投递 */
#define HPET_TN_INT_ROUTE_CAP(cfg)  ((uint32)((cfg) >> 32)) /* [63:32]: 允许路由的 IOAPIC GSI 位图 */

/* =========================================================================
 * 2. HPET 硬件 MMIO 寄存器映射结构
 * ========================================================================= */

/**
 * @brief HPET 单个定时器通道硬件寄存器（偏移 0x100 起，每通道固定 0x20 字节）
 */
typedef struct {
    volatile uint64 config_cap;   /* 0x00: 配置与能力寄存器 (Tn_CONF_CAP) */
    volatile uint64 comparator;   /* 0x08: 比较器目标值寄存器 (Tn_COMPARATOR) */
    volatile uint64 fsb_route;    /* 0x10: FSB/MSI 中断路由寄存器 (Tn_FSB_INT_ROUTE) */
    uint64          reserved;     /* 0x18: 保留，对齐至 0x20 字节边界 */
} __attribute__((packed)) hpet_hw_timer_t;

/**
 * @brief HPET 全局 MMIO 寄存器窗口（映射 0x000 .. 0x4FF 物理页）
 */
typedef struct {
    volatile uint64 general_cap_id;       /* 0x000: 全局能力与 ID 寄存器 */
    uint64          reserved0;            /* 0x008: 保留 */

    volatile uint64 general_config;       /* 0x010: 全局配置寄存器 (ENABLE / LEG_RT) */
    uint64          reserved1;            /* 0x018: 保留 */

    volatile uint64 general_int_status;   /* 0x020: 全局中断状态寄存器 (电平模式 W1C) */
    uint8           reserved2[200];       /* 0x028 .. 0x0EF: 保留填充（200 字节） */

    volatile uint64 main_counter;         /* 0x0F0: 主计数器当前值（64 位单调递增） */
    uint64          reserved3;            /* 0x0F8: 保留 */

    /* 0x100 起为独立定时器通道数组，规范最多 32 个通道 */
    hpet_hw_timer_t timers[HPET_MAX_TIMERS];
} __attribute__((packed)) hpet_hw_regs_t;

/* 编译期硬件布局防线（杜绝任何字段错位） */
_Static_assert(sizeof(hpet_hw_timer_t) == 0x20U, "hpet_hw_timer_t must be 32 bytes");
_Static_assert(__builtin_offsetof(hpet_hw_regs_t, general_cap_id)     == 0x000U, "general_cap_id offset mismatch");
_Static_assert(__builtin_offsetof(hpet_hw_regs_t, general_config)     == 0x010U, "general_config offset mismatch");
_Static_assert(__builtin_offsetof(hpet_hw_regs_t, general_int_status) == 0x020U, "general_int_status offset mismatch");
_Static_assert(__builtin_offsetof(hpet_hw_regs_t, main_counter)       == 0x0F0U, "main_counter offset mismatch");
_Static_assert(__builtin_offsetof(hpet_hw_regs_t, timers)             == 0x100U, "timers offset mismatch");

/* =========================================================================
 * 3. HPET 逻辑通道上下文与全局设备抽象（尾部柔性数组连续布局）
 * ========================================================================= */

struct hpet_device_t;

/**
 * @brief HPET 单个定时器通道软件上下文（紧随 hpet_device_t 尾部连续分布）
 */
typedef struct hpet_timer_t {
    struct hpet_device_t *dev;            /* 反向指向所属 HPET 设备实体 */
    uint8                 id;             /* 通道编号（0 .. num_timers - 1） */
    boolean               is_present;     /* 硬件是否真实存在该通道 */

    /* 硬件能力只读缓存（启动期从 config_cap 解析） */
    boolean               supports_64bit;     /* 比较器是否支持 64 位 */
    boolean               supports_periodic;  /* 是否支持周期性触发模式 */
    boolean               supports_fsb;       /* 是否支持 FSB/MSI 直连 Local APIC 投递 */
    uint32                allowed_irq_bitmap; /* 允许路由到的 IOAPIC GSI 位图（Bit 0..31） */

    /* 通道级细粒度同步与影子缓存（全部热路径使用 spin_lock_irqsave 保护） */
    uint32                lock;           /* 仅保护本通道寄存器与软件状态的 SMP + IRQ 自旋锁 */
    uint64                programmed_ns;  /* 硬件当前装填的绝对纳秒目标（空仓时为 HPET_PROGRAMMED_NS_NONE） */

    /* 动态多核广播花名册（按 nr_possible_cpus 动态分配，彻底解除 64 核上限） */
    uint64               *bc_cpu_mask;    /* 订阅本通道广播唤醒的逻辑 CPU 位图 */
    uint32                bc_mask_words;  /* bc_cpu_mask 占用的 uint64 字数 */
    uint32                bc_cpu_count;   /* 当前订阅 CPU 总数（O(1) 判空，零位图扫描） */

    /* 通道运行状态与中断配置 */
    boolean               is_enabled;         /* 当前通道硬件中断是否已开启 */
    boolean               is_level_triggered; /* 是否采用电平触发（TRUE 时 ISR 须执行 W1C ACK） */
    uint8                 assigned_irq;       /* 当前绑定的 GSI / IRQ 号（待中断子系统完善后接入） */

    /* 业务扩展与回调钩子 */
    void                 *audio_pcm_stream;   /* 预留：高精度音频同步上下文 */
    void                (*isr_callback)(void *ctx);
    void                 *callback_ctx;
} hpet_timer_t;

/**
 * @brief HPET 全局设备抽象（驱动实体，采用尾部柔性数组一次连续分配）
 *
 * 内存布局：[ hpet_device_t 头部 | timers[0] | timers[1] | ... | timers[num_timers - 1] ]
 * 注意：含柔性数组的结构体必须通过 kzalloc 动态分配，并通过全局指针 hpet_dev 访问。
 */
typedef struct hpet_device_t {
    /* 物理与内核 MMIO 虚拟基址 */
    uint64          phys_base_addr; /* 从 ACPI HPET 表读取的物理基址（通常 0xFED00000） */
    hpet_hw_regs_t *hw_regs;        /* 经 io_remap 映射后的非缓存虚拟基址 */

    /* 全局硬件能力与时钟参数（只读缓存） */
    uint64          freq_hz;        /* 物理计数频率（Hz，由 period_fs 四舍五入换算） */
    uint32          period_fs;      /* 单 tick 周期（飞秒） */
    uint8           revision_id;    /* 硬件修订版本号 */
    boolean         supports_64bit; /* 主计数器是否原生 64 位 */
    boolean         legacy_routing; /* 是否支持 Legacy Replacement 路由 */

    /* 设备级自旋锁：仅保护 general_config / 全局重置与 S3 恢复，绝不与单通道热路径竞争 */
    uint32          lock;

    /* 有效定时器通道总数（1 .. 32），决定尾部柔性数组 timers[] 的实际长度 */
    uint8           num_timers;

    /* 尾部柔性数组（必须位于结构体末尾）：与设备头单次连续分配，提升 Cache 局部性 */
    hpet_timer_t    timers[];
} hpet_device_t;

extern hpet_device_t *hpet_dev;
extern clocksource_t  hpet_cs;
extern clockevent_t   hpet_ce0;

/* =========================================================================
 * 4. 对外 API 声明
 * ========================================================================= */

/** 扫描 ACPI HPET 表，一次连续分配设备与通道上下文、重置硬件并注册时钟源与时钟事件 */
void hpet_init(void);

/** 纯硬件重置并启动 HPET 主计数器（零动态分配：停表 -> 屏蔽全通道 -> 清状态 -> 归零 -> 启动） */
void hpet_hw_reset(hpet_device_t *dev);

/** 深度休眠（S3）唤醒恢复入口（零动态分配：重启主计数器并恢复活跃通道硬件配置） */
void hpet_resume(void);

/** clocksource 读接口：读取 HPET 主计数器当前刻度 */
uint64 hpet_cs_read(clocksource_t *cs);

/** clockevent 回调：初始化通道硬件并将当前 CPU 加入广播唤醒名单 */
void hpet_ce_init_hw(clockevent_t *ce);

/** clockevent 回调：将当前 CPU 移出广播名单；若无人订阅则关闭物理通道节电 */
void hpet_ce_stop_hw(clockevent_t *ce);

/** clockevent 回调：编程下一次绝对到期事件（含无锁快筛、同/异构分流与回读防死锁保护） */
void hpet_ce_set_next_event(clockevent_t *ce, uint64 target_ns);

/** HPET 通道硬件中断服务例程（dev_id 须传入对应的 hpet_timer_t *） */
int32 hpet_interrupt_handler(cpu_registers_t *regs, void *dev_id);