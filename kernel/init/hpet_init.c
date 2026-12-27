#include "../x64/acpi.h"
#include "../include/moslib.h"
#include "../drivers/hpet/hpet.h"
#include "../include/printk.h"
#include "../include/vmalloc.h"
#include "../include/slub.h"
#include "../x64/cpu.h"

/* =========================================================================
 * 1. HPET 一次性资源分配与硬件能力探测（柔性数组单次连续分配）
 * ========================================================================= */

/**
 * @brief 扫描 ACPI HPET 表，映射 MMIO、校验硬件能力并一次连续分配设备与全部通道上下文
 *
 * 仅在开机阶段执行一次；采用尾部柔性数组将 hpet_device_t 与 timers[0..N-1]
 * 合并为单次 kzalloc，减少内存碎片并提升多核 Cache 局部性。
 *
 * @return hpet_device_t* 资源就绪返回设备指针；平台无 HPET 或硬件参数异常返回 NULL
 */
static hpet_device_t *hpet_alloc_device_res(void) {
    /* 1. 从 ACPI 查找第 0 号 HPET 静态表 */
    const hpet_t *hpet_table = (const hpet_t *)acpi_get_table(ACPI_SIG_HPET, 0U);
    if (hpet_table == NULL) {
        PR_WARN("[HPET] ACPI HPET table not found, skipping HPET init.\n");
        return NULL;
    }

    /* 2. 校验物理基址并建立 4 KB 非缓存 MMIO 映射 */
    uint64 phys_addr = hpet_table->acpi_generic_address.address;
    if (phys_addr == 0ULL) {
        PR_ERROR("[HPET] ACPI HPET table reported invalid MMIO PA=0.\n");
        return NULL;
    }

    hpet_hw_regs_t *hw_regs = (hpet_hw_regs_t *)io_remap(phys_addr, 4096ULL);
    if (hw_regs == NULL) {
        PR_ERROR("[HPET] io_remap failed for HPET PA=%#lx\n", phys_addr);
        return NULL;
    }

    /* 3. 读取全局能力寄存器并严格校验 period_fs（防除零与越界） */
    uint64 cap       = hw_regs->general_cap_id;
    uint32 period_fs = HPET_CAP_PERIOD_FS(cap);
    if (period_fs == 0U || (uint64)period_fs > HPET_MAX_PERIOD_FS) {
        PR_ERROR("[HPET] Invalid clock period_fs=%d (cap=%#lx)\n", (int32)period_fs, cap);
        return NULL;
    }

    uint8 num_timers = HPET_CAP_NUM_TIMERS(cap);
    if (num_timers > HPET_MAX_TIMERS) {
        num_timers = HPET_MAX_TIMERS;
    }

    /* 4. 一次连续分配 hpet_device_t 头部 + 尾部柔性数组 timers[num_timers] */
    uint64 total_size = (uint64)sizeof(hpet_device_t)
                      + ((uint64)num_timers * (uint64)sizeof(hpet_timer_t));
    hpet_device_t *dev = (hpet_device_t *)kzalloc(total_size);
    if (dev == NULL) {
        PR_ERROR("PANIC: [HPET] kzalloc failed for hpet_device_t (%ld bytes, timers=%d)\n",
                 (int64)total_size, (int32)num_timers);
        while (1) asm_hlt();
    }

    /* 5. 填充设备级只读属性（freq_hz 采用四舍五入降低整数截断误差） */
    dev->phys_base_addr = phys_addr;
    dev->hw_regs        = hw_regs;
    dev->period_fs      = period_fs;
    dev->freq_hz        = (HPET_FEMTOSECS_PER_SEC + ((uint64)period_fs / 2ULL)) / (uint64)period_fs;
    dev->revision_id    = HPET_CAP_REV_ID(cap);
    dev->supports_64bit = ((cap & HPET_CAP_COUNT_SIZE_64) != 0ULL) ? TRUE : FALSE;
    dev->legacy_routing = ((cap & HPET_CAP_LEG_RT_CAP) != 0ULL) ? TRUE : FALSE;
    dev->num_timers     = num_timers;
    dev->lock           = 0U;

    /* 6. 计算 >64 核动态广播位图所需字数，并逐通道解析硬件能力与初始化空仓哨兵 */
    uint32 nr_cpus       = (cpu_info.nr_possible_cpus > 0U) ? cpu_info.nr_possible_cpus : 1U;
    uint32 bc_mask_words = (uint32)(((uint64)nr_cpus + 63ULL) >> 6);

    for (uint8 i = 0U; i < num_timers; i++) {
        hpet_timer_t *timer     = &dev->timers[i];
        uint64        timer_cap = hw_regs->timers[i].config_cap;

        timer->dev                = dev;
        timer->id                 = i;
        timer->is_present         = TRUE;
        timer->supports_periodic  = ((timer_cap & HPET_TN_PER_INT_CAP) != 0ULL) ? TRUE : FALSE;
        timer->supports_64bit     = ((timer_cap & HPET_TN_SIZE_CAP_64) != 0ULL) ? TRUE : FALSE;
        timer->supports_fsb       = ((timer_cap & HPET_TN_FSB_INT_DEL_CAP) != 0ULL) ? TRUE : FALSE;
        timer->allowed_irq_bitmap = HPET_TN_INT_ROUTE_CAP(timer_cap);

        /* 核心修复：必须初始化为 UINT64_MAX，否则首次 set_next_event 会被无锁快筛永久拦死 */
        timer->programmed_ns      = HPET_PROGRAMMED_NS_NONE;
        timer->lock               = 0U;
        timer->is_enabled         = FALSE;
        timer->is_level_triggered = FALSE; /* 默认边沿触发 */

        timer->bc_cpu_mask = (uint64 *)kzalloc((uint64)bc_mask_words * sizeof(uint64));
        if (timer->bc_cpu_mask == NULL) {
            PR_WARN("[HPET] kzalloc bc_cpu_mask failed for timer %d\n", (int32)i);
            timer->bc_mask_words = 0U;
        } else {
            timer->bc_mask_words = bc_mask_words;
        }
        timer->bc_cpu_count = 0U;
    }

    return dev;
}

/* =========================================================================
 * 2. HPET 子系统初始化入口
 * ========================================================================= */

/**
 * @brief 初始化 HPET 子系统并注册高精度时钟源（clocksource）与通道 0 定时器（clockevent）
 *
 * 执行流程：
 *   1) hpet_alloc_device_res() 完成 ACPI 查找、MMIO 映射、能力校验与柔性数组单次分配；
 *   2) hpet_hw_reset() 停止计数器、关闭全通道遗留中断、W1C 清中断状态、归零并启动；
 *   3) 注册 clocksource（priv = hpet_dev）与 clockevent（priv = &hpet_dev->timers[0]）。
 *
 * 前置依赖：acpi_init()、cpu_init()、slub_init()、vmalloc_init() 均已完成。
 */
void hpet_init(void) {
    /* 1. 一次性分配软件/MMIO 资源并解析硬件能力 */
    hpet_dev = hpet_alloc_device_res();
    if (hpet_dev == NULL) {
        return;
    }

    /* 2. 纯硬件安全重置并启动主计数器（清理固件遗留通道中断） */
    hpet_hw_reset(hpet_dev);

    /* 3. 注册 HPET 高精度时钟源（Clocksource） */
    hpet_cs.name    = "hpet";
    hpet_cs.id      = CLOCKSOURCE_ID_HPET;
    hpet_cs.rating  = 250;
    hpet_cs.freq_hz = hpet_dev->freq_hz;
    hpet_cs.mask    = (hpet_dev->supports_64bit == TRUE) ? CS_MASK_64BIT : CS_MASK_32BIT;
    hpet_cs.is_tsc  = FALSE;
    hpet_cs.read    = hpet_cs_read;
    hpet_cs.priv    = hpet_dev;
    clocksource_register(&hpet_cs);

    /* 4. 注册 HPET 通道 0 定时器（Clockevent，priv 直接绑定柔性数组中的通道 0 对象） */
    if (hpet_dev->num_timers > 0U) {
        hpet_ce0.name           = "hpet0";
        hpet_ce0.rating         = 250;
        hpet_ce0.freq_hz        = hpet_dev->freq_hz;
        hpet_ce0.init_hw        = hpet_ce_init_hw;
        hpet_ce0.stop_hw        = hpet_ce_stop_hw;
        hpet_ce0.set_next_event = hpet_ce_set_next_event;
        hpet_ce0.priv           = &hpet_dev->timers[0];
        clockevent_register(&hpet_ce0);
    }

    PR_OK("[HPET] rev=%d timers=%d freq=%ld Hz (%s-bit, fsb0=%d) PA=%#lx VA=%#lx\n",
          (int32)hpet_dev->revision_id,
          (int32)hpet_dev->num_timers,
          (int64)hpet_dev->freq_hz,
          (hpet_dev->supports_64bit == TRUE) ? "64" : "32",
          (hpet_dev->num_timers > 0U && hpet_dev->timers[0].supports_fsb == TRUE) ? 1 : 0,
          hpet_dev->phys_base_addr,
          (uint64)hpet_dev->hw_regs);
}