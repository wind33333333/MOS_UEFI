#pragma once

#include "../x64/cpu_registers.h"
#include "../include/moslib.h"
#include "../time/time_core.h"
#include "../device_core/platform_bus.h"

/**
 * @file hpet.h
 * @brief x86-64 HPET 高精度事件定时器驱动头文件（2 层继承 + driver_data 组合模型）
 *
 * 架构设计要点：
 *   1. 控制面与数据面彻底分离：
 *      - 控制面接入标准 platform_bus（match -> probe -> suspend/resume/shutdown），
 *        并在非 FSB 模式下通过 device_link_add() 建立到 IOAPIC 的跨总线 DAG 依赖边；
 *      - 数据面热路径（hpet_cs_read / hpet_ce_set_next_event / hpet_interrupt_handler）
 *        直接经 cs->priv / ce->priv / dev_id 直达硬件寄存器，零总线查找开销。
 *   2. 严格遵循“2 层继承 + driver_data 组合”模型（对齐 Linux 驱动模型）：
 *      - 枚举层（hpet_init.c）仅解析 ACPI HPET 静态表，通过 platform_device_alloc() 注册
 *        通用 platform_device_t（附带 MMIO 资源与只读 hpet_plat_data_t）；
 *      - 驱动层（hpet.c）在 probe() 中映射 MMIO、校验时钟周期、独立分配纯驱动私有结构体
 *        hpet_device_t（头部 + 尾部柔性数组 timers[]），经 platform_set_drvdata() 绑定。
 */

/* =========================================================================
 * 1. HPET 硬件寄存器位域常量与能力解码宏（Intel IA-PC HPET Spec 1.0a）
 * ========================================================================= */

/** 1 秒 = 10^15 飞秒（femtoseconds），用于由 period_fs 换算主频 Hz */
#define HPET_FEMTOSECS_PER_SEC      1000000000000000ULL

/** 规范允许的最大计数周期：10^8 fs = 100 ns（对应最低合法频率 10 MHz） */
#define HPET_MAX_PERIOD_FS          100000000ULL

/** 规范规定的单颗 HPET 控制器最大物理比较器通道数 */
#define HPET_MAX_TIMERS             32U

/**
 * 影子缓存“空仓”哨兵值（UINT64_MAX）：
 *   表示当前物理通道没有挂起的未到期闹钟；任何合法的绝对目标纳秒 target_ns 均小于此值，
 *   确保无锁快筛 (target_ns >= programmed_ns) 在首次装填或 ISR 触发后必然放行。
 */
#define HPET_PROGRAMMED_NS_NONE     0xFFFFFFFFFFFFFFFFULL

/** 比较器回读防漏触发补枪的最小步进下限（ticks），防止极低频虚拟环境下被截断为 0 */
#define HPET_MIN_TICKS_FLOOR        16ULL

/** platform_bus 兼容性匹配字符串（供 platform_bus_match 自动撮合 hpet_driver） */
#define HPET_COMPATIBLE_STR         "x86,hpet"

/* -------------------- 1.1 全局能力与 ID 寄存器 (偏移 0x000) -------------------- */

#define HPET_CAP_REV_ID(cap)        ((uint8)((cap) & 0xFFULL))               /* [7:0]: 硬件修订号 */
#define HPET_CAP_NUM_TIMERS(cap)    ((uint8)((((cap) >> 8) & 0x1FULL) + 1ULL)) /* [12:8]+1: 通道总数 */
#define HPET_CAP_COUNT_SIZE_64      (1ULL << 13) /* Bit 13: 1 = 主计数器原生 64 位 */
#define HPET_CAP_LEG_RT_CAP         (1ULL << 15) /* Bit 15: 1 = 支持 Legacy Replacement 路由 */
#define HPET_CAP_PERIOD_FS(cap)     ((uint32)((cap) >> 32)) /* [63:32]: 单 tick 飞秒周期 */

/* -------------------- 1.2 全局配置寄存器 (偏移 0x010) -------------------- */

#define HPET_CFG_ENABLE             (1ULL << 0)  /* Bit 0: ENABLE_CNF，总开关（启动/暂停主计数器） */
#define HPET_CFG_LEGACY_RT          (1ULL << 1)  /* Bit 1: LEG_RT_CNF，接管传统 PIT(GSI2)/RTC(GSI8) */

/* -------------------- 1.3 定时器通道 N 配置与能力寄存器 (0x100 + 0x20*N) -------------------- */

#define HPET_TN_INT_TYPE_LEVEL      (1ULL << 1)  /* Bit 1: 0 = 边沿触发(Edge)，1 = 电平触发(Level) */
#define HPET_TN_INT_ENB_CNF         (1ULL << 2)  /* Bit 2: 1 = 允许该通道向外触发硬件中断 */
#define HPET_TN_TYPE_CNF            (1ULL << 3)  /* Bit 3: 0 = One-Shot 单次模式，1 = 周期模式 */
#define HPET_TN_PER_INT_CAP         (1ULL << 4)  /* Bit 4 (只读): 1 = 硬件支持周期模式 */
#define HPET_TN_SIZE_CAP_64         (1ULL << 5)  /* Bit 5 (只读): 1 = 比较器支持 64 位 */
#define HPET_TN_VAL_SET_CNF         (1ULL << 6)  /* Bit 6: 周期模式下允许直接写入累加器 */
#define HPET_TN_32MODE_CNF          (1ULL << 8)  /* Bit 8: 1 = 强制该通道工作在 32 位兼容模式 */
#define HPET_TN_INT_ROUTE_SHIFT     9U           /* Bit [13:9]: IOAPIC 路由 GSI 编号 */
#define HPET_TN_INT_ROUTE_MASK      (0x1FULL << HPET_TN_INT_ROUTE_SHIFT)
#define HPET_TN_FSB_EN_CNF          (1ULL << 14) /* Bit 14: 1 = 启用 FSB/MSI 直连 Local APIC 投递 */
#define HPET_TN_FSB_INT_DEL_CAP     (1ULL << 15) /* Bit 15 (只读): 1 = 硬件支持 FSB/MSI 投递 */
#define HPET_TN_INT_ROUTE_CAP(cfg)  ((uint32)((cfg) >> 32)) /* [63:32]: 允许路由的 IOAPIC GSI 位图 */

/* =========================================================================
 * 2. HPET 硬件 MMIO 寄存器映射结构（全部寄存器字段标记 volatile）
 * ========================================================================= */

/** 单个 HPET 定时器通道寄存器块（偏移 0x100 起，每通道严格占 32 字节） */
typedef struct {
    volatile uint64 config_cap;   /* 0x00: Tn_CONF_CAP 配置与能力寄存器 */
    volatile uint64 comparator;   /* 0x08: Tn_COMPARATOR 目标比较值寄存器 */
    volatile uint64 fsb_route;    /* 0x10: Tn_FSB_INT_ROUTE FSB/MSI 路由寄存器 */
    uint64          reserved;     /* 0x18: 保留对齐填充 */
} __attribute__((packed)) hpet_hw_timer_t;

/** HPET 全局 MMIO 寄存器窗口（映射 4 KB 非缓存物理页） */
typedef struct {
    volatile uint64 general_cap_id;       /* 0x000: 全局能力与 ID 寄存器 */
    uint64          reserved0;            /* 0x008: 保留 */
    volatile uint64 general_config;       /* 0x010: 全局配置寄存器 */
    uint64          reserved1;            /* 0x018: 保留 */
    volatile uint64 general_int_status;   /* 0x020: 全局中断状态寄存器（电平触发 W1C） */
    uint8           reserved2[200];       /* 0x028..0x0EF: 保留填充 */
    volatile uint64 main_counter;         /* 0x0F0: 64 位单调递增主计数器 */
    uint64          reserved3;            /* 0x0F8: 保留 */
    hpet_hw_timer_t timers[HPET_MAX_TIMERS]; /* 0x100 起：最多 32 个独立通道 */
} __attribute__((packed)) hpet_hw_regs_t;

/* 编译期硬件布局防线 */
_Static_assert(sizeof(hpet_hw_timer_t) == 0x20U, "hpet_hw_timer_t must be 32 bytes");
_Static_assert(__builtin_offsetof(hpet_hw_regs_t, general_cap_id)     == 0x000U, "general_cap_id offset mismatch");
_Static_assert(__builtin_offsetof(hpet_hw_regs_t, general_config)     == 0x010U, "general_config offset mismatch");
_Static_assert(__builtin_offsetof(hpet_hw_regs_t, general_int_status) == 0x020U, "general_int_status offset mismatch");
_Static_assert(__builtin_offsetof(hpet_hw_regs_t, main_counter)       == 0x0F0U, "main_counter offset mismatch");
_Static_assert(__builtin_offsetof(hpet_hw_regs_t, timers)             == 0x100U, "timers offset mismatch");

/* =========================================================================
 * 3. 固件平台元数据（platform_data）与纯驱动私有上下文（driver_data）
 *
 * 彻底告别 3 层继承：
 *   - 枚举层通过 platform_device_alloc() 携带只读 hpet_plat_data_t；
 *   - 驱动层在 probe() 中按实际通道数分配 hpet_device_t + timers[]，
 *     通过 platform_set_drvdata(pdev, hpet) 组合挂载到 device_t.driver_data。
 * ========================================================================= */

/**
 * @brief ACPI HPET 枚举层传递给 HPET 驱动的只读平台元数据（存入 pdev->platform_data）
 */
typedef struct {
    uint8  hpet_number;  /* ACPI HPET 表声明的实例序号（0, 1, ...） */
    uint16 minimum_tick; /* ACPI HPET 表声明的最小安全 Tick 间隔 */
} hpet_plat_data_t;

struct hpet_device_t;

/**
 * @brief HPET 单个定时器通道软件上下文（紧随 hpet_device_t 尾部连续分布）
 */
typedef struct hpet_timer_t {
    struct hpet_device_t *dev;            /* 反向指向所属 HPET 控制器私有上下文，解除单设备硬编码 */
    uint8                 id;             /* 通道编号（0 .. num_timers - 1） */
    boolean               is_present;     /* 硬件是否真实存在该通道 */

    /* 启动期只读硬件能力缓存 */
    boolean               supports_64bit;     /* 比较器是否原生支持 64 位 */
    boolean               supports_periodic;  /* 是否支持硬件周期模式 */
    boolean               supports_fsb;       /* 是否支持 FSB/MSI 直连 Local APIC 投递 */
    uint32                allowed_irq_bitmap; /* 允许路由的 IOAPIC GSI 位图（Bit 0..31） */

    /* 通道级细粒度同步与影子缓存（全部热路径使用 spin_lock_irqsave 防 ISR 重入死锁） */
    uint32                lock;           /* 仅保护本通道寄存器与状态的 SMP + IRQ 自旋锁 */
    uint64                programmed_ns;  /* 硬件当前装填的最早到期绝对纳秒（空仓为 UINT64_MAX） */

    /* 动态多核广播花名册（按 nr_possible_cpus 分配，突破 64 核限制） */
    uint64               *bc_cpu_mask;    /* 订阅本通道广播唤醒的逻辑 CPU 位图 */
    uint32                bc_mask_words;  /* bc_cpu_mask 占用的 uint64 字数 */
    uint32                bc_cpu_count;   /* 当前订阅 CPU 总数（O(1) 判空） */

    /* 通道运行状态与中断配置 */
    boolean               is_enabled;         /* 当前通道硬件中断使能状态 */
    boolean               is_level_triggered; /* 是否为电平触发（TRUE 时 ISR 须 W1C 清状态位） */
    uint8                 assigned_irq;       /* 当前分配的 GSI / IRQ 号（待中断子系统完善后接入） */

    /* 上层业务扩展与中断回调钩子 */
    void                 *audio_pcm_stream;   /* 预留：高精度音频同步上下文 */
    void                (*isr_callback)(void *ctx);
    void                 *callback_ctx;
} hpet_timer_t;

/**
 * @brief HPET 驱动私有运行时上下文（纯组合对象，不继承 platform_device_t）
 *
 * 内存连续布局（在 hpet_plat_probe 中单次 kzalloc，在 hpet_plat_remove 中 kfree）：
 *   [ hpet_device_t 头部 | timers[0] | ... | timers[num_timers - 1] ]
 */
typedef struct hpet_device_t {
    platform_device_t *pdev;           /* 反向指向所属平台设备（组合关系，非内嵌继承） */

    uint64             phys_base_addr; /* 从 platform_device MMIO 资源读取的物理基址 */
    hpet_hw_regs_t    *hw_regs;        /* 经 io_remap 映射后的非缓存虚拟基址 */

    /* 全局硬件能力与时钟参数只读缓存 */
    uint64             freq_hz;        /* 物理计数频率（Hz，四舍五入降低整数截断误差） */
    uint32             period_fs;      /* 单 tick 周期（飞秒） */
    uint16             minimum_tick;   /* ACPI HPET 表声明的最小安全 Tick 间隔 */
    uint8              hpet_number;    /* ACPI HPET 表声明的实例序号（0, 1, ...） */
    uint8              revision_id;    /* 硬件修订版本号 */
    boolean            supports_64bit; /* 主计数器是否原生 64 位 */
    boolean            legacy_routing; /* 是否支持 Legacy Replacement 路由 */

    uint32             lock;           /* 设备级锁：仅保护 general_config 与全局重置，不与单通道热路径竞争 */
    uint8              num_timers;     /* 有效物理通道总数（1..32），决定尾部柔性数组长度 */

    /* 尾部柔性数组（必须位于结构体末尾）：与驱动私有头单次连续分配 */
    hpet_timer_t       timers[];
} hpet_device_t;

/** 全局 HPET 平台驱动实例与系统主时钟源 / 主广播定时器对象 */
extern platform_driver_t hpet_driver;
extern clocksource_t     hpet_cs;
extern clockevent_t      hpet_ce0;

/* =========================================================================
 * 4. 对外 API 声明
 * ========================================================================= */

/** 注册 hpet_driver 并单遍扫描 ACPI HPET 表注册平台设备（自动触发 probe 与时钟注册） */
void hpet_init(void);

/** 纯硬件重置并启动单个 HPET 控制器（零动态分配：停表 -> 禁全通道 -> W1C 清状态 -> 归零 -> 启动） */
void hpet_hw_reset(hpet_device_t *dev);

/** S3 深度休眠唤醒恢复单个 HPET 控制器（重启主计数器并恢复活跃通道硬件使能） */
void hpet_resume_device(hpet_device_t *dev);

/** S3 全局唤醒恢复兼容入口（如通过 device_resume_all() 唤醒则会自动按 DAG 序触发） */
void hpet_resume(void);

/** clocksource 读接口：读取对应 HPET 控制器主计数器当前硬件刻度 */
uint64 hpet_cs_read(clocksource_t *cs);

/** clockevent 回调：初始化通道硬件并将当前 CPU 加入动态广播唤醒名单 */
void hpet_ce_init_hw(clockevent_t *ce);

/** clockevent 回调：将当前 CPU 移出广播名单；若全系统无人订阅则物理停表节电 */
void hpet_ce_stop_hw(clockevent_t *ce);

/** clockevent 回调：编程下一次绝对到期事件（含无锁快筛、同/异构分流与 32/64 位回读补枪） */
void hpet_ce_set_next_event(clockevent_t *ce, uint64 target_ns);

/** HPET 通道硬件中断服务例程（dev_id 须传入对应的 hpet_timer_t *） */
int32 hpet_interrupt_handler(cpu_registers_t *regs, void *dev_id);