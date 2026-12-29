#include "hpet.h"
#include "../mm/percpu.h"
#include "../x64/cpu_registers.h"
#include "../x64/cpu.h"
#include "../../include/printk.h"

/**
 * @file hpet.c
 * @brief x86-64 HPET 高精度时钟源、广播时钟事件与标准 platform_driver 实现
 *
 * 设计亮点：
 *   1. 全路径并发安全：所有通道操作均使用 spin_lock_irqsave/restore，杜绝持锁期间被同核
 *      HPET 中断重入引发自死锁；
 *   2. 三道防线定时器编程引擎：无锁快筛 -> 同/异构时钟源分流（带多控制器防误判校验）
 *      -> 64/32 位回绕感知回读补枪（防 NMI/SMI 打断导致错过比较值死等）；
 *   3. 完整融入 device_core：probe() 自动挂入 g_clock_class，且对非 FSB 通道自动建立到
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
        hpet_resume_device((hpet_device_t *)dev->driver_data);
    }
    return 0;
}

/**
 * @brief S3 全局唤醒恢复兼容入口（通过遍历 g_clock_class 恢复全部 HPET 控制器）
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
 * 3. 标准 Platform 驱动生命周期回调（match -> probe -> suspend/resume）
 * ========================================================================= */

/** 平台总线兼容性匹配表（以 NULL 结尾） */
static const char8 *const g_hpet_match_table[] = {
    HPET_COMPATIBLE_STR,
    NULL
};

/**
 * @brief device_class_for_each 回调：将首个主中断控制器（IOAPIC）与本 HPET 建立 DAG 依赖边
 */
static int32 hpet_link_irqchip_cb(device_t *irq_dev, void *ctx) {
    device_t *hpet_dev = (device_t *)ctx;
    /* 建立有向依赖边 (ioapic -> hpet)：S3 唤醒时强制 IOAPIC 先恢复，休眠时 HPET 先停表 */
    (void)device_link_add(irq_dev, hpet_dev, DL_FLAG_PM_ORDER | DL_FLAG_STATELESS);
    return 1;
}

/**
 * @brief Platform 驱动 probe 回调：重置硬件、挂入 g_clock_class、建 DAG 依赖并注册时钟源
 */
static int32 hpet_plat_probe(device_t *dev) {
    platform_device_t *pdev = CONTAINER_OF(dev, platform_device_t, dev);
    hpet_device_t     *hpet = CONTAINER_OF(pdev, hpet_device_t, pdev);

    /* 1. 校验平台设备是否已提供合法 MMIO 资源与有效映射 */
    const dev_resource_t *mmio = platform_get_resource(pdev, DEV_RES_MMIO, 0U);
    if (mmio == NULL || hpet->hw_regs == NULL) {
        PR_ERROR("[HPET] probe failed: missing MMIO resource on '%s'\n", dev->name);
        return -1;
    }

    dev->driver_data = hpet;

    /* 2. 纯硬件安全重置并启动主计数器 */
    hpet_hw_reset(hpet);

    /* 3. 挂入跨总线功能类 g_clock_class */
    (void)device_attach_class(dev, &g_clock_class);

    /* 4. 若通道 0 不支持 FSB/MSI 直连，则依赖 IOAPIC 转发中断，建立 DAG 电源顺序依赖边 */
    if (hpet->num_timers > 0U && hpet->timers[0].supports_fsb == FALSE) {
        (void)device_class_for_each(&g_irqchip_class, hpet_link_irqchip_cb, dev);
    }

    /* 5. 将首个有效 HPET 注册为系统全局高精度时钟源（hpet_cs）与通道 0 广播定时器（hpet_ce0） */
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
 * @brief Platform 驱动 remove / shutdown 回调：停止主计数器并屏蔽所有物理通道中断
 */
static void hpet_plat_remove(device_t *dev) {
    hpet_device_t *hpet = (hpet_device_t *)dev->driver_data;
    if (hpet == NULL) {
        return;
    }
    if (hpet->hw_regs != NULL) {
        hpet->hw_regs->general_config = 0ULL;
        for (uint8 i = 0U; i < hpet->num_timers; i++) {
            hpet->hw_regs->timers[i].config_cap &= ~HPET_TN_INT_ENB_CNF;
            hpet->timers[i].is_enabled = FALSE;
        }
    }
    dev->driver_data = NULL;
}

/**
 * @brief Platform 驱动 suspend 回调：S3 休眠前关闭 HPET 主计数器
 */
static int32 hpet_plat_suspend(device_t *dev) {
    hpet_device_t *hpet = (hpet_device_t *)dev->driver_data;
    if (hpet != NULL && hpet->hw_regs != NULL) {
        hpet->hw_regs->general_config = 0ULL;
    }
    return 0;
}

/**
 * @brief Platform 驱动 resume 回调（由 device_resume_all() 按 DAG 拓扑序在 IOAPIC 之后调用）
 */
static int32 hpet_plat_resume(device_t *dev) {
    hpet_device_t *hpet = (hpet_device_t *)dev->driver_data;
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
        .shutdown = hpet_plat_remove
    },
    .match_table = g_hpet_match_table
};