#include "hpet.h"
#include "../mm/percpu.h"
#include "../x64/cpu_registers.h"
#include "../x64/cpu.h"
#include "../include/printk.h"
#include "../include/slub.h"
#include "../include/vmalloc.h"

/**
 * @file hpet.c
 * @brief x86-64 HPET 高精度时钟源、广播时钟事件与标准 platform_driver 实现（2 层继承 + driver_data 组合）
 *
 * 设计亮点：
 *   1. 严格的 2 层继承 + driver_data 组合边界：
 *      - hpet_init.c 仅传递标准 platform_device_t（MMIO 资源 + hpet_plat_data_t）；
 *      - hpet_plat_probe() 负责 io_remap、校验 period_fs、单次分配 hpet_device_t + timers[]
 *        及各通道多核广播位图，并通过 platform_set_drvdata() 绑定；
 *      - hpet_plat_remove() 独立停机并释放全部驱动私有内存，不破坏底层 platform_device_t。
 *   2. 全路径并发安全：所有通道操作均使用 spin_lock_irqsave/restore，杜绝持锁期间被同核
 *      HPET 中断重入引发自死锁；
 *   3. 三道防线定时器编程引擎：无锁快筛 -> 同/异构时钟源分流（带多控制器防误判校验）
 *      -> 64/32 位回绕感知回读补枪（防 NMI/SMI 打断导致错过比较值死等）；
 *   4. 完整融入 device_core：probe() 自动挂入 g_clock_class，且对非 FSB 通道自动建立到
 *      IOAPIC 的跨总线 DAG 依赖边（保证 S3 唤醒时 IOAPIC 必先于 HPET 恢复）。
 */

/* 引用 device_core_init.c 中注册的功能设备类 */
extern device_class_t g_clock_class;
extern device_class_t g_irqchip_class;

/* 系统主 HPET 高精度时钟源对象（Clocksource） */
clocksource_t hpet_cs = {0};

/* 系统主 HPET 通道 0 广播定时器对象（Clockevent） */
clockevent_t hpet_ce0 = {0};

/* =========================================================================
 * 1. 纯硬件重置与 S3 深度休眠唤醒恢复（零动态分配，可重复调用）
 * ========================================================================= */

/**
 * @brief 内部无锁辅助：按控制器与通道硬件能力计算安全 One-Shot 配置字
 */
static inline uint64 hpet_calc_oneshot_cfg(const hpet_device_t *dev,
                                           const hpet_timer_t  *timer,
                                           uint64               orig_cfg) {
    uint64 cfg = orig_cfg;

    /* 强制设为单次触发模式（One-Shot，清 Bit 3） */
    cfg &= ~HPET_TN_TYPE_CNF;

    /* 按通道触发模式设置 Bit 1（边沿触发置 0，电平触发置 1） */
    if (timer->is_level_triggered == TRUE) {
        cfg |= HPET_TN_INT_TYPE_LEVEL;
    } else {
        cfg &= ~HPET_TN_INT_TYPE_LEVEL;
    }

    /* 若主计数器或该通道仅支持 32 位，强制置位 32 位模式避免高 32 位残留干扰 */
    if (dev->supports_64bit == FALSE || timer->supports_64bit == FALSE) {
        cfg |= HPET_TN_32MODE_CNF;
    } else {
        cfg &= ~HPET_TN_32MODE_CNF;
    }
    return cfg;
}

/**
 * @brief 纯硬件重置并启动单个 HPET 控制器（严格遵循 Intel HPET 1.0a 启动顺序）
 *
 * 执行步骤：
 *   1. 关闭总开关（general_config = 0），暂停主计数器并清除 Legacy Replacement；
 *   2. 遍历全部物理通道：关闭 UEFI/旧固件可能遗留的中断使能，重置为安全 One-Shot 态，
 *      并将软件影子缓存 programmed_ns 重置为空仓哨兵 UINT64_MAX；
 *   3. 对 general_int_status 执行 Write-1-to-Clear，清空所有历史挂起电平中断位；
 *   4. 将主计数器归零并置位 ENABLE_CNF 正式启动计数。
 */
void hpet_hw_reset(hpet_device_t *dev) {
    if (dev == NULL || dev->hw_regs == NULL) {
        return;
    }

    uint64 irq_flags;
    spin_lock_irqsave(&dev->lock, &irq_flags);

    /* 1. 停止主计数器，确保后续寄存器修改期间无意外触发 */
    dev->hw_regs->general_config = 0ULL;

    /* 2. 逐通道清理遗留中断使能与软件影子状态 */
    for (uint8 i = 0U; i < dev->num_timers; i++) {
        hpet_timer_t *timer = &dev->timers[i];
        uint64        cfg   = dev->hw_regs->timers[i].config_cap;

        cfg &= ~(HPET_TN_INT_ENB_CNF | HPET_TN_TYPE_CNF | HPET_TN_FSB_EN_CNF);
        cfg = hpet_calc_oneshot_cfg(dev, timer, cfg);

        timer->programmed_ns = HPET_PROGRAMMED_NS_NONE;
        timer->is_enabled    = FALSE;
        dev->hw_regs->timers[i].config_cap = cfg;
    }

    /* 3. Write-1-to-Clear 清空全部通道遗留挂起中断状态 */
    uint64 clear_mask = (dev->num_timers >= 64U) ? ~0ULL : ((1ULL << dev->num_timers) - 1ULL);
    dev->hw_regs->general_int_status = clear_mask;

    /* 4. 归零主计数器并正式启动全局计数 */
    dev->hw_regs->main_counter   = 0ULL;
    dev->hw_regs->general_config = HPET_CFG_ENABLE;

    spin_unlock_irqrestore(&dev->lock, irq_flags);
}

/**
 * @brief S3 唤醒恢复单个 HPET 控制器：重启主计数器并恢复休眠前仍在使用的广播通道
 */
void hpet_resume_device(hpet_device_t *dev) {
    if (dev == NULL || dev->hw_regs == NULL) {
        return;
    }

    hpet_hw_reset(dev);

    for (uint8 i = 0U; i < dev->num_timers; i++) {
        hpet_timer_t *timer = &dev->timers[i];
        uint64 irq_flags;

        spin_lock_irqsave(&timer->lock, &irq_flags);
        if (timer->bc_cpu_count > 0U) {
            uint64 cfg = dev->hw_regs->timers[i].config_cap;
            cfg = hpet_calc_oneshot_cfg(dev, timer, cfg);
            /* TODO: 待中断子系统完善后，在此同步恢复该通道的 FSB/MSI 或 IOAPIC GSI 路由 */
            cfg |= HPET_TN_INT_ENB_CNF;
            dev->hw_regs->timers[i].config_cap = cfg;
            timer->is_enabled = TRUE;
        }
        spin_unlock_irqrestore(&timer->lock, irq_flags);
    }
}

static int32 hpet_resume_cb(device_t *dev, void *ctx) {
    (void)ctx;
    if (dev->driver == &hpet_driver.drv) {
        hpet_resume_device((hpet_device_t *)dev_get_drvdata(dev));
    }
    return 0;
}

/**
 * @brief S3 全局唤醒恢复兼容入口（通过遍历 g_clock_class + dev_get_drvdata 恢复全部 HPET）
 */
void hpet_resume(void) {
    (void)device_class_for_each(&g_clock_class, hpet_resume_cb, NULL);
}

/* =========================================================================
 * 2. Clocksource / Clockevent 热路径（直连硬件，零总线查询开销）
 * ========================================================================= */

/**
 * @brief 读取 HPET 主计数器当前硬件刻度（若主计数器为 32 位则显式掩码高 32 位）
 */
uint64 hpet_cs_read(clocksource_t *cs) {
    const hpet_device_t *dev = (const hpet_device_t *)cs->priv;
    uint64 cnt = dev->hw_regs->main_counter;
    return (dev->supports_64bit == TRUE) ? cnt : (cnt & 0xFFFFFFFFULL);
}

/**
 * @brief 初始化通道硬件并将当前逻辑 CPU 登记进动态广播花名册
 */
void hpet_ce_init_hw(clockevent_t *ce) {
    hpet_timer_t *timer = (hpet_timer_t *)ce->priv;
    if (timer == NULL || timer->dev == NULL || timer->dev->hw_regs == NULL) {
        return;
    }

    hpet_device_t *dev    = timer->dev;
    uint32         cpu_id = this_cpu_read(&percpu_cpu_desc.logical_id);
    uint32         word   = cpu_id >> 6;
    uint64         bit    = 1ULL << (cpu_id & 63U);
    uint64         irq_flags;

    spin_lock_irqsave(&timer->lock, &irq_flags);

    /* 1. 仅当对应位从 0 -> 1 跳变时递增 bc_cpu_count，保证计数准确 */
    if (timer->bc_cpu_mask != NULL && word < timer->bc_mask_words) {
        if ((timer->bc_cpu_mask[word] & bit) == 0ULL) {
            timer->bc_cpu_mask[word] |= bit;
            timer->bc_cpu_count++;
        }
    }

    /* 2. 配置该通道为 One-Shot 模式并放行中断使能 */
    uint64 cfg = dev->hw_regs->timers[timer->id].config_cap;
    cfg = hpet_calc_oneshot_cfg(dev, timer, cfg);
    /* TODO: 待中断子系统完善后，在此配置 FSB/MSI（优先）或 IOAPIC 高位 GSI 路由 */
    cfg |= HPET_TN_INT_ENB_CNF;
    dev->hw_regs->timers[timer->id].config_cap = cfg;
    timer->is_enabled = TRUE;

    spin_unlock_irqrestore(&timer->lock, irq_flags);
}

/**
 * @brief 将当前逻辑 CPU 移出通道广播名单；若全系统已无人订阅则物理停表节电
 */
void hpet_ce_stop_hw(clockevent_t *ce) {
    hpet_timer_t *timer = (hpet_timer_t *)ce->priv;
    if (timer == NULL || timer->dev == NULL || timer->dev->hw_regs == NULL) {
        return;
    }

    hpet_device_t *dev    = timer->dev;
    uint32         cpu_id = this_cpu_read(&percpu_cpu_desc.logical_id);
    uint32         word   = cpu_id >> 6;
    uint64         bit    = 1ULL << (cpu_id & 63U);
    uint64         irq_flags;

    spin_lock_irqsave(&timer->lock, &irq_flags);

    /* 1. 仅当对应位从 1 -> 0 跳变时递减 bc_cpu_count */
    if (timer->bc_cpu_mask != NULL && word < timer->bc_mask_words) {
        if ((timer->bc_cpu_mask[word] & bit) != 0ULL) {
            timer->bc_cpu_mask[word] &= ~bit;
            if (timer->bc_cpu_count > 0U) {
                timer->bc_cpu_count--;
            }
        }
    }

    /* 2. O(1) 判空：全部 CPU 均已退出广播时关断通道硬件中断并重置空仓哨兵 */
    if (timer->bc_cpu_count == 0U) {
        dev->hw_regs->timers[timer->id].config_cap &= ~HPET_TN_INT_ENB_CNF;
        timer->is_enabled    = FALSE;
        timer->programmed_ns = HPET_PROGRAMMED_NS_NONE;
    }

    spin_unlock_irqrestore(&timer->lock, irq_flags);
}

/**
 * @brief 编程 HPET 通道的下一次绝对到期事件（三道防线：快筛 + 同/异构分流 + 回读补枪）
 */
void hpet_ce_set_next_event(clockevent_t *ce, uint64 target_ns) {
    hpet_timer_t *timer = (hpet_timer_t *)ce->priv;
    if (timer == NULL || timer->dev == NULL || timer->dev->hw_regs == NULL) {
        return;
    }

    hpet_device_t  *dev     = timer->dev;
    hpet_hw_regs_t *hw_regs = dev->hw_regs;

    /* 第一道防线：无锁极速快筛（若新事件晚于或等于当前已装填的最早时间，直接零开销返回） */
    if (target_ns >= *(volatile uint64 *)&timer->programmed_ns) {
        return;
    }

    uint64 irq_flags;
    spin_lock_irqsave(&timer->lock, &irq_flags);

    /* Double-Check：防止抢锁窗口内已有另一核装填了更早的到期时间 */
    if (target_ns < timer->programmed_ns) {
        /* 计算约 5 us 对应的安全防漏步进（带下限保护，防极低频下截断为 0） */
        uint64 min_ticks = ce->freq_hz / 200000ULL;
        if (min_ticks < HPET_MIN_TICKS_FLOOR) {
            min_ticks = HPET_MIN_TICKS_FLOOR;
        }

        uint64 target_cycles = 0ULL;

        /*
         * 第二道防线：同构/异构时钟源分流
         * 必须同时满足 hpet_cs.priv == dev，防止多 HPET 场景下副控制器误套主控制器的绝对刻度。
         */
        if (hpet_cs.priv == dev &&
            time_ns_to_cycles(target_ns, CLOCKSOURCE_ID_HPET, &target_cycles)) {
            /* [A. 同构快路径] 本控制器即当前主时钟源，纯数学直推目标 tick（省一次 MMIO 读） */
        } else {
            /* [B. 异构/副控制器路径] 按相对延迟换算 tick 后叠加本控制器当前主计数器 */
            uint64 now_ns   = get_uptime_ns();
            uint64 delay_ns = (target_ns > now_ns) ? (target_ns - now_ns) : 1000ULL;
            uint64 delay_cycles = (uint64)(((__uint128_t)delay_ns * ce->ns_to_dev_mult
                                            + ce->ns_to_dev_mask) >> ce->ns_to_dev_shift);
            if (delay_cycles < min_ticks) {
                delay_cycles = min_ticks;
            }
            target_cycles = hw_regs->main_counter + delay_cycles;
        }

        /* 第三道防线：写入比较器后立即回读主计数器，防 NMI/SMI 打断导致错过目标值而死等回绕 */
        boolean use_64bit = (dev->supports_64bit == TRUE && timer->supports_64bit == TRUE)
                          ? TRUE : FALSE;

        if (use_64bit == TRUE) {
            hw_regs->timers[timer->id].comparator = target_cycles;
            uint64 now_cnt = hw_regs->main_counter;
            if ((int64)(target_cycles - now_cnt) < (int64)min_ticks) {
                hw_regs->timers[timer->id].comparator = now_cnt + min_ticks;
            }
        } else {
            /* 32 位模式严格采用 32 位有符号差值处理 2^32 回绕 */
            uint32 target32 = (uint32)target_cycles;
            hw_regs->timers[timer->id].comparator = (uint64)target32;
            uint32 now32 = (uint32)hw_regs->main_counter;
            if ((int32)(target32 - now32) < (int32)min_ticks) {
                hw_regs->timers[timer->id].comparator = (uint64)(uint32)(now32 + (uint32)min_ticks);
            }
        }

        /* 更新影子缓存，记录当前硬件已装填的最早到期时间 */
        timer->programmed_ns = target_ns;
    }

    spin_unlock_irqrestore(&timer->lock, irq_flags);
}

/**
 * @brief HPET 通道硬件中断服务例程（ISR）
 */
int32 hpet_interrupt_handler(cpu_registers_t *regs, void *dev_id) {
    (void)regs;
    hpet_timer_t *timer = (hpet_timer_t *)dev_id;
    if (timer == NULL || timer->dev == NULL || timer->dev->hw_regs == NULL) {
        return -1;
    }

    hpet_hw_regs_t *hw_regs  = timer->dev->hw_regs;
    uint64          stat_bit = 1ULL << timer->id;

    /* 1. 电平触发模式下必须检查并 W1C 清除 general_int_status 挂起位，防止中断风暴 */
    if (timer->is_level_triggered == TRUE) {
        if ((hw_regs->general_int_status & stat_bit) == 0ULL) {
            return -1; /* 共享电平线上非本通道触发 */
        }
        hw_regs->general_int_status = stat_bit;
    }

    /* 2. 持通道关中断自旋锁重置影子缓存为空仓，放行下一次闹钟装填 */
    uint64 irq_flags;
    spin_lock_irqsave(&timer->lock, &irq_flags);
    timer->programmed_ns = HPET_PROGRAMMED_NS_NONE;
    spin_unlock_irqrestore(&timer->lock, irq_flags);

    /* 3. 派发上层 time_core 或外设注册的回调 */
    if (timer->isr_callback != NULL) {
        timer->isr_callback(timer->callback_ctx);
    }
    return 0;
}

/* =========================================================================
 * 3. 标准 Platform 驱动生命周期回调（2 层继承 + driver_data 组合）
 * ========================================================================= */

/** 平台总线兼容性匹配表（以 NULL 结尾） */
static const char8 *const g_hpet_match_table[] = {
    HPET_COMPATIBLE_STR,
    NULL
};

/**
 * @brief device_class_for_each 回调：将主中断控制器（IOAPIC）与本 HPET 建立 DAG 依赖边
 *
 * TODO(irq_core): 待中断子系统为通道 0 分配具体 GSI 后，应改用 ioapic_find_by_gsi(gsi, NULL)
 *                 精准定位负责该 GSI 的那一颗 IOAPIC，以兼容多路服务器多 IOAPIC 拓扑。
 */
static int32 hpet_link_irqchip_cb(device_t *irq_dev, void *ctx) {
    device_t *hpet_dev = (device_t *)ctx;
    /* 建立有向依赖边 (ioapic -> hpet)：S3 唤醒与关机严格保证 IOAPIC 先恢复、晚静默 */
    (void)device_link_add(irq_dev, hpet_dev, DL_FLAG_PM_ORDER | DL_FLAG_STATELESS);
    return 1;
}

/**
 * @brief 内部辅助：静默单个 HPET 控制器（关闭主计数器与全部通道硬件中断）
 */
static void hpet_silence_hw(hpet_device_t *hpet) {
    if (hpet == NULL || hpet->hw_regs == NULL) {
        return;
    }
    hpet->hw_regs->general_config = 0ULL;
    for (uint8 i = 0U; i < hpet->num_timers; i++) {
        hpet->hw_regs->timers[i].config_cap &= ~HPET_TN_INT_ENB_CNF;
        hpet->timers[i].is_enabled = FALSE;
    }
}

/**
 * @brief Platform 驱动 probe 回调：映射 MMIO、分配驱动私有对象、重置硬件并接入功能类与 DAG
 *
 * 相比旧版 3 层继承的核心改进：
 *   - 仅通过 to_platform_device(dev) 完成第 1 层 -> 第 2 层转换；
 *   - 所有 MMIO 映射、周期校验、柔性数组 timers[] 及多核广播位图分配全部归属驱动 probe；
 *   - 分配完成后经 platform_set_drvdata(pdev, hpet) 挂载，生命周期与平台设备彻底解耦。
 */
static int32 hpet_plat_probe(device_t *dev) {
    platform_device_t      *pdev  = to_platform_device(dev);
    const dev_resource_t   *mmio  = platform_get_resource(pdev, DEV_RES_MMIO, 0U);
    const hpet_plat_data_t *pdata = (const hpet_plat_data_t *)platform_get_platdata(pdev);

    if (mmio == NULL || pdata == NULL || mmio->start == 0ULL) {
        PR_ERROR("[HPET] probe failed: missing MMIO resource or platform_data on '%s'\n",
                 dev->name);
        return -1;
    }

    /* 1. 建立 4 KB 非缓存 MMIO 映射 */
    uint64          map_size = (mmio->end >= mmio->start) ? (mmio->end - mmio->start + 1ULL) : 4096ULL;
    hpet_hw_regs_t *hw_regs  = (hpet_hw_regs_t *)io_remap(mmio->start, map_size);
    if (hw_regs == NULL) {
        PR_ERROR("[HPET] probe failed: io_remap failed for '%s' PA=%#lx\n",
                 dev->name, mmio->start);
        return -1;
    }

    /* 2. 读取全局能力寄存器并严格校验 period_fs（防除零与超规范 100ns 越界） */
    uint64 cap       = hw_regs->general_cap_id;
    uint32 period_fs = HPET_CAP_PERIOD_FS(cap);
    if (period_fs == 0U || (uint64)period_fs > HPET_MAX_PERIOD_FS) {
        PR_ERROR("[HPET] probe failed: '%s' invalid clock period_fs=%d (cap=%#lx)\n",
                 dev->name, (int32)period_fs, cap);
        return -1;
    }

    uint8 num_timers = HPET_CAP_NUM_TIMERS(cap);
    if (num_timers > HPET_MAX_TIMERS) {
        num_timers = HPET_MAX_TIMERS;
    }

    /*
     * 2.5 延迟探测检查（DEV_ERR_PROBE_DEFER）：
     * 若通道 0 不支持 FSB/MSI 直连，则必须依赖 IOAPIC 转发中断；
     * 若此时 IOAPIC 尚未就绪（例如启动顺序调整导致 hpet_init 先于 ioapic_init），
     * 提前返回 DEV_ERR_PROBE_DEFER 零泄漏退回，待 IOAPIC probe 成功后由核心层自动重试。
     */
    if (num_timers > 0U &&
        (hw_regs->timers[0].config_cap & HPET_TN_FSB_INT_DEL_CAP) == 0ULL &&
        g_irqchip_class.dev_count == 0U) {
        PR_INFO("[HPET] '%s' waiting for irqchip (IOAPIC), deferring probe.\n", dev->name);
        /* TODO(vmalloc): 若 vmalloc 提供 io_unmap/vunmap，在此释放 hw_regs 映射 */
        return DEV_ERR_PROBE_DEFER;
    }

    /* 3. 单次连续分配纯驱动私有结构体：hpet_device_t 头部 + 尾部柔性数组 timers[num_timers] */
    uint64 total_size = (uint64)sizeof(hpet_device_t)
                      + ((uint64)num_timers * (uint64)sizeof(hpet_timer_t));
    hpet_device_t *hpet = (hpet_device_t *)kzalloc(total_size);
    if (hpet == NULL) {
        PR_ERROR("[HPET] probe failed: kzalloc(%ld bytes) OOM on '%s'\n",
                 (int64)total_size, dev->name);
        /* TODO(vmalloc): 若 vmalloc 提供 io_unmap/vunmap，在此回收 hw_regs 映射防泄漏 */
        return -1;
    }

    /* 4. 填充设备级只读属性（freq_hz 采用四舍五入减少整数截断误差） */
    hpet->pdev           = pdev;
    hpet->phys_base_addr = mmio->start;
    hpet->hw_regs        = hw_regs;
    hpet->period_fs      = period_fs;
    hpet->freq_hz        = (HPET_FEMTOSECS_PER_SEC + ((uint64)period_fs / 2ULL)) / (uint64)period_fs;
    hpet->minimum_tick   = pdata->minimum_tick;
    hpet->hpet_number    = pdata->hpet_number;
    hpet->revision_id    = HPET_CAP_REV_ID(cap);
    hpet->supports_64bit = ((cap & HPET_CAP_COUNT_SIZE_64) != 0ULL) ? TRUE : FALSE;
    hpet->legacy_routing = ((cap & HPET_CAP_LEG_RT_CAP) != 0ULL) ? TRUE : FALSE;
    hpet->num_timers     = num_timers;
    hpet->lock           = 0U;

    /* 5. 按系统可能核数（突破 64 核上限）为每个通道分配动态广播位图并初始化空仓哨兵 */
    uint32 nr_cpus       = (cpu_info.nr_possible_cpus > 0U) ? cpu_info.nr_possible_cpus : 1U;
    uint32 bc_mask_words = (uint32)(((uint64)nr_cpus + 63ULL) >> 6);

    for (uint8 i = 0U; i < num_timers; i++) {
        hpet_timer_t *timer     = &hpet->timers[i];
        uint64        timer_cap = hw_regs->timers[i].config_cap;

        timer->dev                = hpet;
        timer->id                 = i;
        timer->is_present         = TRUE;
        timer->supports_periodic  = ((timer_cap & HPET_TN_PER_INT_CAP) != 0ULL) ? TRUE : FALSE;
        timer->supports_64bit     = ((timer_cap & HPET_TN_SIZE_CAP_64) != 0ULL) ? TRUE : FALSE;
        timer->supports_fsb       = ((timer_cap & HPET_TN_FSB_INT_DEL_CAP) != 0ULL) ? TRUE : FALSE;
        timer->allowed_irq_bitmap = HPET_TN_INT_ROUTE_CAP(timer_cap);

        /* 核心初始化：必须置为 UINT64_MAX，否则首次 set_next_event 会被无锁快筛永久拦截 */
        timer->programmed_ns      = HPET_PROGRAMMED_NS_NONE;
        timer->lock               = 0U;
        timer->is_enabled         = FALSE;
        timer->is_level_triggered = FALSE; /* 默认边沿触发 */

        timer->bc_cpu_mask = (uint64 *)kzalloc((uint64)bc_mask_words * sizeof(uint64));
        if (timer->bc_cpu_mask == NULL) {
            PR_WARN("[HPET] '%s' kzalloc bc_cpu_mask failed for timer %d\n",
                    dev->name, (int32)i);
            timer->bc_mask_words = 0U;
        } else {
            timer->bc_mask_words = bc_mask_words;
        }
        timer->bc_cpu_count = 0U;
    }

    /* 6. 绑定驱动私有上下文到平台设备基类 driver_data */
    platform_set_drvdata(pdev, hpet);

    /* 7. 纯硬件安全重置并启动主计数器 */
    hpet_hw_reset(hpet);

    /* 8. 挂入跨总线功能类 g_clock_class */
    (void)device_attach_class(dev, &g_clock_class);

    /* 9. 若通道 0 不支持 FSB/MSI 直连，则依赖 IOAPIC 转发中断，建立 DAG 电源顺序依赖边 */
    if (hpet->num_timers > 0U && hpet->timers[0].supports_fsb == FALSE) {
        (void)device_class_for_each(&g_irqchip_class, hpet_link_irqchip_cb, dev);
    }

    /* 10. 将首个有效 HPET 注册为系统全局高精度时钟源（hpet_cs）与通道 0 广播定时器（hpet_ce0） */
    if (hpet_cs.priv == NULL) {
        hpet_cs.name    = "hpet";
        hpet_cs.id      = CLOCKSOURCE_ID_HPET;
        hpet_cs.rating  = 250;
        hpet_cs.freq_hz = hpet->freq_hz;
        hpet_cs.mask    = (hpet->supports_64bit == TRUE) ? CS_MASK_64BIT : CS_MASK_32BIT;
        hpet_cs.is_tsc  = FALSE;
        hpet_cs.read    = hpet_cs_read;
        hpet_cs.priv    = hpet;
        clocksource_register(&hpet_cs);

        if (hpet->num_timers > 0U) {
            hpet_ce0.name           = "hpet0";
            hpet_ce0.rating         = 250;
            hpet_ce0.freq_hz        = hpet->freq_hz;
            hpet_ce0.init_hw        = hpet_ce_init_hw;
            hpet_ce0.stop_hw        = hpet_ce_stop_hw;
            hpet_ce0.set_next_event = hpet_ce_set_next_event;
            hpet_ce0.priv           = &hpet->timers[0];
            clockevent_register(&hpet_ce0);
        }
    }

    PR_INFO("[HPET] '%s' (acpi_num=%d) rev=%d timers=%d freq=%ld Hz (%s-bit, fsb0=%d) PA=%#lx VA=%#lx\n",
            dev->name,
            (int32)hpet->hpet_number,
            (int32)hpet->revision_id,
            (int32)hpet->num_timers,
            (int64)hpet->freq_hz,
            (hpet->supports_64bit == TRUE) ? "64" : "32",
            (hpet->num_timers > 0U && hpet->timers[0].supports_fsb == TRUE) ? 1 : 0,
            hpet->phys_base_addr,
            (uint64)hpet->hw_regs);
    return 0;
}

/**
 * @brief Platform 驱动 remove 回调：停机并释放全部驱动私有内存（不破坏底层 platform_device_t）
 */
static void hpet_plat_remove(device_t *dev) {
    hpet_device_t *hpet = (hpet_device_t *)dev_get_drvdata(dev);
    if (hpet == NULL) {
        return;
    }

    hpet_silence_hw(hpet);

    /* 若全局时钟对象正指向本实例，先清空悬空指针 */
    if (hpet_cs.priv == hpet) {
        hpet_cs.priv = NULL;
    }
    if (hpet->num_timers > 0U && hpet_ce0.priv == &hpet->timers[0]) {
        hpet_ce0.priv = NULL;
    }

    /* 释放各通道动态广播位图与驱动私有结构体本身 */
    for (uint8 i = 0U; i < hpet->num_timers; i++) {
        if (hpet->timers[i].bc_cpu_mask != NULL) {
            kfree(hpet->timers[i].bc_cpu_mask);
            hpet->timers[i].bc_cpu_mask = NULL;
        }
    }

    /* TODO(vmalloc): 若 vmalloc 提供 io_unmap/vunmap，在此释放 hpet->hw_regs 映射 */
    dev_set_drvdata(dev, NULL);
    kfree(hpet);
}

/**
 * @brief Platform 驱动 shutdown 回调：关机/重启前仅停表静默（不释放内存）
 */
static void hpet_plat_shutdown(device_t *dev) {
    hpet_silence_hw((hpet_device_t *)dev_get_drvdata(dev));
}

/**
 * @brief Platform 驱动 suspend 回调：S3 休眠前关闭 HPET 主计数器
 */
static int32 hpet_plat_suspend(device_t *dev) {
    hpet_device_t *hpet = (hpet_device_t *)dev_get_drvdata(dev);
    if (hpet != NULL && hpet->hw_regs != NULL) {
        hpet->hw_regs->general_config = 0ULL;
    }
    return 0;
}

/**
 * @brief Platform 驱动 resume 回调（由 device_resume_all() 按 DAG 拓扑序在 IOAPIC 之后调用）
 */
static int32 hpet_plat_resume(device_t *dev) {
    hpet_device_t *hpet = (hpet_device_t *)dev_get_drvdata(dev);
    if (hpet == NULL) {
        return -1;
    }
    hpet_resume_device(hpet);
    return 0;
}

/** 全局 HPET 平台驱动描述符 */
platform_driver_t hpet_driver = {
    .drv = {
        .name     = "hpet",
        .bus      = &platform_bus,
        .probe    = hpet_plat_probe,
        .remove   = hpet_plat_remove,
        .suspend  = hpet_plat_suspend,
        .resume   = hpet_plat_resume,
        .shutdown = hpet_plat_shutdown
    },
    .match_table = g_hpet_match_table
};