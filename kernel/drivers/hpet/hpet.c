#include "hpet.h"
#include "../mm/percpu.h"
#include "../x64/cpu_registers.h"
#include "../x64/cpu.h"
#include "../../include/printk.h"

/* HPET 全局设备实体指针（由 hpet_init 按柔性数组尺寸一次连续分配，无 HPET 时为 NULL） */
hpet_device_t *hpet_dev = NULL;

/* HPET 高精度时钟源对象（Clocksource） */
clocksource_t hpet_cs = {0};

/* HPET 通道 0 广播定时器对象（Clockevent） */
clockevent_t hpet_ce0 = {0};

/* =========================================================================
 * 1. 纯硬件重置与 S3 深度休眠唤醒恢复（零动态分配，可重复调用）
 * ========================================================================= */

/**
 * @brief 内部无锁辅助：按硬件能力计算单个通道的安全 One-Shot 初始配置字
 */
static inline uint64 hpet_calc_oneshot_cfg(const hpet_device_t *dev,
                                           const hpet_timer_t  *timer,
                                           uint64               orig_cfg) {
    uint64 cfg = orig_cfg;

    /* 强制 One-Shot 单次模式（清 Bit 3） */
    cfg &= ~HPET_TN_TYPE_CNF;

    /* 按通道触发模式设置 Bit 1（默认边沿触发；若标记电平触发则置 1） */
    if (timer->is_level_triggered == TRUE) {
        cfg |= HPET_TN_INT_TYPE_LEVEL;
    } else {
        cfg &= ~HPET_TN_INT_TYPE_LEVEL;
    }

    /* 若主计数器或该通道仅支持 32 位，强制置位 32 位兼容模式，防止高 32 位残留干扰 */
    if (dev->supports_64bit == FALSE || timer->supports_64bit == FALSE) {
        cfg |= HPET_TN_32MODE_CNF;
    } else {
        cfg &= ~HPET_TN_32MODE_CNF;
    }

    return cfg;
}

/**
 * @brief 纯硬件重置并启动 HPET（零动态分配，开机初始化与 S3 唤醒均可复用）
 *
 * 严格遵循 Intel HPET 规范启动顺序：
 *   1) 先停止全局主计数器（ENABLE_CNF = 0），防止修改期间发生误触发；
 *   2) 遍历所有通道关闭遗留中断使能（清除 UEFI/旧固件可能残留的定时通道）；
 *   3) 对 general_int_status 执行 Write-1-to-Clear，清空所有历史挂起中断标志；
 *   4) 将主计数器清零并重新使能全局计数（ENABLE_CNF = 1）。
 *
 * @param dev 已完成柔性数组分配且 hw_regs 有效的 HPET 设备实体
 */
void hpet_hw_reset(hpet_device_t *dev) {
    if (dev == NULL || dev->hw_regs == NULL) {
        return;
    }

    uint64 irq_flags;
    spin_lock_irqsave(&dev->lock, &irq_flags);

    /* 1. 暂停主计数器（同时清零 Legacy Replacement 位，避免干扰标准路由） */
    dev->hw_regs->general_config = 0ULL;

    /* 2. 遍历所有物理通道：关闭遗留中断使能、重置为安全 One-Shot 态并清空软件影子缓存 */
    for (uint8 i = 0U; i < dev->num_timers; i++) {
        hpet_timer_t *timer = &dev->timers[i];
        uint64        cfg   = dev->hw_regs->timers[i].config_cap;

        cfg &= ~(HPET_TN_INT_ENB_CNF | HPET_TN_TYPE_CNF | HPET_TN_FSB_EN_CNF);
        cfg = hpet_calc_oneshot_cfg(dev, timer, cfg);

        timer->programmed_ns = HPET_PROGRAMMED_NS_NONE;
        timer->is_enabled    = FALSE;
        dev->hw_regs->timers[i].config_cap = cfg;
    }

    /* 3. Write-1-to-Clear 清空所有通道可能遗留的电平中断挂起位 */
    uint64 clear_mask = (dev->num_timers >= 64U) ? ~0ULL : ((1ULL << dev->num_timers) - 1ULL);
    dev->hw_regs->general_int_status = clear_mask;

    /* 4. 归零主计数器并正式启动全局计数 */
    dev->hw_regs->main_counter   = 0ULL;
    dev->hw_regs->general_config = HPET_CFG_ENABLE;

    spin_unlock_irqrestore(&dev->lock, irq_flags);
}

/**
 * @brief 深度休眠（S3）唤醒恢复入口（零动态分配）
 *
 * S3 断电唤醒后 HPET 主计数器与各通道配置寄存器均已复位，本函数负责：
 *   1) 调用 hpet_hw_reset() 重启主计数器并清理硬件脏状态；
 *   2) 对休眠前仍有 CPU 订阅广播的通道，恢复其硬件中断使能（后续中断路由完善后
 *      在此同步恢复 FSB/MSI 或 IOAPIC GSI 路由配置）。
 */
void hpet_resume(void) {
    if (hpet_dev == NULL || hpet_dev->hw_regs == NULL) {
        return;
    }

    hpet_hw_reset(hpet_dev);

    for (uint8 i = 0U; i < hpet_dev->num_timers; i++) {
        hpet_timer_t *timer = &hpet_dev->timers[i];
        uint64 irq_flags;

        spin_lock_irqsave(&timer->lock, &irq_flags);
        if (timer->bc_cpu_count > 0U) {
            uint64 cfg = hpet_dev->hw_regs->timers[i].config_cap;
            cfg = hpet_calc_oneshot_cfg(hpet_dev, timer, cfg);
            /* TODO: 待中断子系统完善后，在此恢复该通道的 FSB/MSI 或 IOAPIC GSI 路由 */
            cfg |= HPET_TN_INT_ENB_CNF;
            hpet_dev->hw_regs->timers[i].config_cap = cfg;
            timer->is_enabled = TRUE;
        }
        spin_unlock_irqrestore(&timer->lock, irq_flags);
    }

    PR_INFO("[HPET] Resumed main counter & %d timer channel(s).\n", (int32)hpet_dev->num_timers);
}

/* =========================================================================
 * 2. Clocksource 读接口
 * ========================================================================= */

/**
 * @brief 读取 HPET 主计数器当前硬件刻度
 *
 * 若硬件主计数器为 32 位，显式屏蔽高 32 位确保返回值与 clocksource.mask 严格一致。
 */
uint64 hpet_cs_read(clocksource_t *cs) {
    const hpet_device_t *dev = (const hpet_device_t *)cs->priv;
    uint64 cnt = dev->hw_regs->main_counter;
    return (dev->supports_64bit == TRUE) ? cnt : (cnt & 0xFFFFFFFFULL);
}

/* =========================================================================
 * 3. Clockevent 通道生命周期管理（支持任意通道与 >64 核动态广播位图）
 * ========================================================================= */

/**
 * @brief 初始化指定 HPET 通道硬件，并将当前 CPU 加入广播叫早名单
 *
 * 注意：ce->priv 直接指向对应的 hpet_timer_t 实例，彻底解除 timers[0] 硬编码；
 *       全路径使用 spin_lock_irqsave，杜绝持锁期间被同核 HPET 中断重入引发自死锁。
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

    /* 1. 登记当前 CPU 到动态广播位图（仅当位从 0 -> 1 跳变时递增计数） */
    if (timer->bc_cpu_mask != NULL && word < timer->bc_mask_words) {
        if ((timer->bc_cpu_mask[word] & bit) == 0ULL) {
            timer->bc_cpu_mask[word] |= bit;
            timer->bc_cpu_count++;
        }
    }

    /* 2. 配置该物理通道寄存器：设为 One-Shot 模式并放行中断使能 */
    uint64 cfg = dev->hw_regs->timers[timer->id].config_cap;
    cfg = hpet_calc_oneshot_cfg(dev, timer, cfg);
    /* TODO: 待中断子系统完善后，在此配置 FSB/MSI（优先）或 IOAPIC 高位 GSI 路由 */
    cfg |= HPET_TN_INT_ENB_CNF;
    dev->hw_regs->timers[timer->id].config_cap = cfg;
    timer->is_enabled = TRUE;

    spin_unlock_irqrestore(&timer->lock, irq_flags);
}

/**
 * @brief 将当前 CPU 移出通道广播名单；若全系统已无人订阅则物理停表节电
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

    /* 1. 从动态广播位图划掉当前 CPU（仅当位从 1 -> 0 跳变时递减计数） */
    if (timer->bc_cpu_mask != NULL && word < timer->bc_mask_words) {
        if ((timer->bc_cpu_mask[word] & bit) != 0ULL) {
            timer->bc_cpu_mask[word] &= ~bit;
            if (timer->bc_cpu_count > 0U) {
                timer->bc_cpu_count--;
            }
        }
    }

    /* 2. O(1) 判定是否所有 CPU 均已退出：无订阅者时彻底关断该通道中断并重置空仓哨兵 */
    if (timer->bc_cpu_count == 0U) {
        dev->hw_regs->timers[timer->id].config_cap &= ~HPET_TN_INT_ENB_CNF;
        timer->is_enabled    = FALSE;
        timer->programmed_ns = HPET_PROGRAMMED_NS_NONE;
    }

    spin_unlock_irqrestore(&timer->lock, irq_flags);
}

/* =========================================================================
 * 4. HPET 定时器编程引擎：无锁快筛 + 同/异构分流 + 32/64 位回读防漏触发
 * ========================================================================= */

/**
 * @brief 编程 HPET 通道的下一次绝对到期时间（单位：纳秒）
 *
 * 三道防线：
 *   1) 无锁快筛：若 target_ns 晚于或等于当前已装填的最早时间，直接返回，零锁竞争、零 MMIO；
 *   2) 同构/异构分流：主时钟源为 HPET 时纯数学直推目标 tick（免读主计数器）；
 *      为 TSC 等异构时钟源时按相对延迟加当前主计数器刻度；
 *   3) 回读补枪（同时兼容 64 位与 32 位比较器回绕）：写完比较器立刻回读主计数器，
 *      若期间被 NMI/SMI 打断导致已错过或距离不足 min_ticks，立即向后补推 min_ticks 触发中断。
 */
void hpet_ce_set_next_event(clockevent_t *ce, uint64 target_ns) {
    hpet_timer_t *timer = (hpet_timer_t *)ce->priv;
    if (timer == NULL || timer->dev == NULL || timer->dev->hw_regs == NULL) {
        return;
    }

    hpet_device_t  *dev     = timer->dev;
    hpet_hw_regs_t *hw_regs = dev->hw_regs;

    /* 第一道防线：无锁极速过滤（注意初始化必须将 programmed_ns 置为 HPET_PROGRAMMED_NS_NONE） */
    if (target_ns >= *(volatile uint64 *)&timer->programmed_ns) {
        return;
    }

    uint64 irq_flags;
    spin_lock_irqsave(&timer->lock, &irq_flags);

    /* Double-Check：防止抢锁窗口内已被其他 CPU 装填了更早的到期时间 */
    if (target_ns < timer->programmed_ns) {
        /* 计算最小防漏步进（约 5 us 对应的 tick 数），并设安全下限防截断为 0 */
        uint64 min_ticks = ce->freq_hz / 200000ULL;
        if (min_ticks < HPET_MIN_TICKS_FLOOR) {
            min_ticks = HPET_MIN_TICKS_FLOOR;
        }

        uint64 target_cycles = 0ULL;

        /* 第二道防线：同构/异构时钟源分流 */
        if (time_ns_to_cycles(target_ns, CLOCKSOURCE_ID_HPET, &target_cycles)) {
            /* [A. 同构路线] 系统当前时钟源即为 HPET，纯数学直接算出绝对目标刻度 */
        } else {
            /* [B. 异构降级路线] 当前时钟源为 TSC 等，换算相对延迟后叠加主计数器 */
            uint64 now_ns   = get_uptime_ns();
            uint64 delay_ns = (target_ns > now_ns) ? (target_ns - now_ns) : 1000ULL;

            uint64 delay_cycles = (uint64)(((__uint128_t)delay_ns * ce->ns_to_dev_mult
                                            + ce->ns_to_dev_mask) >> ce->ns_to_dev_shift);
            if (delay_cycles < min_ticks) {
                delay_cycles = min_ticks;
            }
            target_cycles = hw_regs->main_counter + delay_cycles;
        }

        /* 第三道防线：按 64 位或 32 位模式写入比较器并执行回读防死锁补枪 */
        boolean use_64bit = (dev->supports_64bit == TRUE && timer->supports_64bit == TRUE)
                          ? TRUE : FALSE;

        if (use_64bit == TRUE) {
            hw_regs->timers[timer->id].comparator = target_cycles;
            uint64 now_cnt = hw_regs->main_counter;

            if ((int64)(target_cycles - now_cnt) < (int64)min_ticks) {
                hw_regs->timers[timer->id].comparator = now_cnt + min_ticks;
            }
        } else {
            /* 32 位主计数器或 32 位比较器模式：严格用 32 位有符号差值处理回绕 */
            uint32 target32 = (uint32)target_cycles;
            hw_regs->timers[timer->id].comparator = (uint64)target32;
            uint32 now32 = (uint32)hw_regs->main_counter;

            if ((int32)(target32 - now32) < (int32)min_ticks) {
                hw_regs->timers[timer->id].comparator = (uint64)(uint32)(now32 + (uint32)min_ticks);
            }
        }

        /* 刷新影子缓存，标记当前硬件已装填的最早到期时间 */
        timer->programmed_ns = target_ns;
    }

    spin_unlock_irqrestore(&timer->lock, irq_flags);
}

/* =========================================================================
 * 5. HPET 通道硬件中断服务例程 (ISR)
 * ========================================================================= */

/**
 * @brief HPET 定时器通道中断处理函数
 *
 * @param regs   中断现场寄存器上下文
 * @param dev_id 注册中断时绑定的通道指针（hpet_timer_t *）
 * @return int32 处理成功返回 0，非本通道触发返回 -1
 */
int32 hpet_interrupt_handler(cpu_registers_t *regs, void *dev_id) {
    (void)regs;
    hpet_timer_t *timer = (hpet_timer_t *)dev_id;
    if (timer == NULL || timer->dev == NULL || timer->dev->hw_regs == NULL) {
        return -1;
    }

    hpet_hw_regs_t *hw_regs  = timer->dev->hw_regs;
    uint64          stat_bit = 1ULL << timer->id;

    /* 1. 电平触发模式下必须核查并 W1C 清除 general_int_status 挂起位，防止中断风暴 */
    if (timer->is_level_triggered == TRUE) {
        if ((hw_regs->general_int_status & stat_bit) == 0ULL) {
            return -1; /* 共享电平线上非本通道触发 */
        }
        hw_regs->general_int_status = stat_bit;
    }

    /* 2. 持关中断自旋锁重置影子缓存为“空仓”，放行后续新闹钟编程 */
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