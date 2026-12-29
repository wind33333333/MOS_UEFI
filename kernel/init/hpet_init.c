#include "../x64/acpi.h"
#include "../include/moslib.h"
#include "../drivers/hpet/hpet.h"
#include "../include/printk.h"
#include "../include/vmalloc.h"
#include "../include/slub.h"
#include "../x64/cpu.h"

/**
 * @file hpet_init.c
 * @brief HPET 子系统启动探测与平台设备注册入口（对应 init/hpet_init.c）
 *
 * 接入 platform_bus 后采用极简单遍扫描模式（彻底告别 hpet_info_t 全局指针数组）：
 *   1. 注册 hpet_driver 到 platform_bus；
 *   2. 按索引 0, 1, 2... 逐张拉取 ACPI HPET 静态表，完成 MMIO 映射、周期校验与
 *      柔性数组单次连续分配后，调用 platform_device_register()；
 *   3. 总线框架自动触发 match -> hpet_plat_probe()，完成硬件重置、挂载 g_clock_class、
 *      建立到 IOAPIC 的 DAG 依赖边，并注册主时钟源 hpet_cs 与通道 0 广播定时器 hpet_ce0。
 */

/* =========================================================================
 * 1. 内部辅助：设备对象析构回调与极简实例命名
 * ========================================================================= */

/**
 * @brief 当 HPET 设备原子引用计数归零时，依次释放各通道广播位图及整块连续设备内存
 */
static void hpet_device_release(device_t *dev) {
    platform_device_t *pdev = CONTAINER_OF(dev, platform_device_t, dev);
    hpet_device_t     *hpet = CONTAINER_OF(pdev, hpet_device_t, pdev);

    for (uint8 i = 0U; i < hpet->num_timers; i++) {
        if (hpet->timers[i].bc_cpu_mask != NULL) {
            kfree(hpet->timers[i].bc_cpu_mask);
            hpet->timers[i].bc_cpu_mask = NULL;
        }
    }
    kfree(hpet);
}

/**
 * @brief 生成可读实例名（如 "hpet0", "hpet1"，零 snprintf 依赖）
 */
static void hpet_format_name(char8 *buf, uint32 idx) {
    const char8 *prefix = "hpet";
    uint32 p = 0U;
    while (prefix[p] != '\0') {
        buf[p] = prefix[p];
        p++;
    }
    if (idx < 10U) {
        buf[p++] = (char8)('0' + idx);
    } else {
        buf[p++] = (char8)('0' + ((idx / 10U) % 10U));
        buf[p++] = (char8)('0' + (idx % 10U));
    }
    buf[p] = '\0';
}

/* =========================================================================
 * 2. 单个 HPET 控制器资源分配与硬件能力解析（柔性数组单次连续分配）
 * ========================================================================= */

/**
 * @brief 依据单张 ACPI HPET 表映射 MMIO、校验硬件周期并一次连续分配设备头与 timers[]
 *
 * @param hpet_table 指向对应实例的 ACPI HPET 静态表
 * @return hpet_device_t* 资源就绪返回设备指针；MMIO 无效、映射失败或时钟周期异常返回 NULL
 */
static hpet_device_t *hpet_alloc_device_res(const hpet_t *hpet_table) {
    if (hpet_table == NULL) {
        return NULL;
    }

    /* 1. 校验物理基址并建立 4 KB 非缓存 MMIO 映射 */
    uint64 phys_addr = hpet_table->acpi_generic_address.address;
    if (phys_addr == 0ULL) {
        PR_ERROR("[HPET] ACPI HPET#%d reported invalid MMIO PA=0.\n",
                 (int32)hpet_table->hpet_number);
        return NULL;
    }

    hpet_hw_regs_t *hw_regs = (hpet_hw_regs_t *)io_remap(phys_addr, 4096ULL);
    if (hw_regs == NULL) {
        PR_ERROR("[HPET] io_remap failed for HPET#%d PA=%#lx\n",
                 (int32)hpet_table->hpet_number, phys_addr);
        return NULL;
    }

    /* 2. 读取全局能力寄存器并严格校验 period_fs（防除零与超规范 100ns 越界） */
    uint64 cap       = hw_regs->general_cap_id;
    uint32 period_fs = HPET_CAP_PERIOD_FS(cap);
    if (period_fs == 0U || (uint64)period_fs > HPET_MAX_PERIOD_FS) {
        PR_ERROR("[HPET] HPET#%d invalid clock period_fs=%d (cap=%#lx)\n",
                 (int32)hpet_table->hpet_number, (int32)period_fs, cap);
        return NULL;
    }

    uint8 num_timers = HPET_CAP_NUM_TIMERS(cap);
    if (num_timers > HPET_MAX_TIMERS) {
        num_timers = HPET_MAX_TIMERS;
    }

    /* 3. 单次连续分配 hpet_device_t 头部 + 尾部柔性数组 timers[num_timers] */
    uint64 total_size = (uint64)sizeof(hpet_device_t)
                      + ((uint64)num_timers * (uint64)sizeof(hpet_timer_t));
    hpet_device_t *dev = (hpet_device_t *)kzalloc(total_size);
    if (dev == NULL) {
        PR_ERROR("PANIC: [HPET] kzalloc failed for HPET#%d (%ld bytes)\n",
                 (int32)hpet_table->hpet_number, (int64)total_size);
        while (1) asm_hlt();
    }

    /* 4. 填充设备级只读属性（freq_hz 采用四舍五入减少整数截断误差） */
    dev->phys_base_addr = phys_addr;
    dev->hw_regs        = hw_regs;
    dev->period_fs      = period_fs;
    dev->freq_hz        = (HPET_FEMTOSECS_PER_SEC + ((uint64)period_fs / 2ULL)) / (uint64)period_fs;
    dev->minimum_tick   = hpet_table->minimum_tick;
    dev->hpet_number    = hpet_table->hpet_number;
    dev->revision_id    = HPET_CAP_REV_ID(cap);
    dev->supports_64bit = ((cap & HPET_CAP_COUNT_SIZE_64) != 0ULL) ? TRUE : FALSE;
    dev->legacy_routing = ((cap & HPET_CAP_LEG_RT_CAP) != 0ULL) ? TRUE : FALSE;
    dev->num_timers     = num_timers;
    dev->lock           = 0U;

    /* 5. 按系统可能核数（突破 64 核上限）为每个通道分配动态广播位图并初始化空仓哨兵 */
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

        /* 核心初始化：必须置为 UINT64_MAX，否则首次 set_next_event 会被无锁快筛永久拦截 */
        timer->programmed_ns      = HPET_PROGRAMMED_NS_NONE;
        timer->lock               = 0U;
        timer->is_enabled         = FALSE;
        timer->is_level_triggered = FALSE; /* 默认边沿触发 */

        timer->bc_cpu_mask = (uint64 *)kzalloc((uint64)bc_mask_words * sizeof(uint64));
        if (timer->bc_cpu_mask == NULL) {
            PR_WARN("[HPET] HPET#%d kzalloc bc_cpu_mask failed for timer %d\n",
                    (int32)dev->hpet_number, (int32)i);
            timer->bc_mask_words = 0U;
        } else {
            timer->bc_mask_words = bc_mask_words;
        }
        timer->bc_cpu_count = 0U;
    }

    return dev;
}

/* =========================================================================
 * 3. HPET 子系统初始化入口
 * ========================================================================= */

/**
 * @brief 初始化 HPET 子系统（注册平台驱动 + 单遍扫描 ACPI HPET 表注册平台设备）
 *
 * 前置依赖：acpi_init()、cpu_init()、slub_init()、vmalloc_init()、device_core_init()、
 *           ioapic_init()（推荐先于 HPET，便于 probe 中直接建立到 IOAPIC 的 DAG 依赖边）。
 */
void hpet_init(void) {
    /* 1. 先注册 hpet_driver 到 platform_bus */
    if (platform_driver_register(&hpet_driver) != 0) {
        PR_ERROR("[HPET] Failed to register hpet_driver on platform_bus.\n");
        return;
    }

    /* 2. 单遍扫描全部 ACPI HPET 表并注册为标准平台设备，自动触发 match -> hpet_plat_probe() */
    uint32 idx = 0U;
    for (;;) {
        const hpet_t *hpet_table = (const hpet_t *)acpi_get_table(ACPI_SIG_HPET, idx);
        if (hpet_table == NULL) {
            break;
        }

        hpet_device_t *dev = hpet_alloc_device_res(hpet_table);
        if (dev == NULL) {
            idx++;
            continue;
        }

        /* 填充标准 MMIO 资源描述与兼容匹配标识（platform_device_register 会自动保留 release） */
        dev->res[0].type  = DEV_RES_MMIO;
        dev->res[0].flags = 0U;
        dev->res[0].start = dev->phys_base_addr;
        dev->res[0].end   = dev->phys_base_addr + 4095ULL;
        dev->res[0].name  = "hpet-mmio";

        dev->pdev.compatible    = HPET_COMPATIBLE_STR;
        dev->pdev.resources     = dev->res;
        dev->pdev.num_resources = 1U;
        dev->pdev.platform_data = NULL;
        dev->pdev.dev.release   = hpet_device_release;

        char8 dev_name[DEVICE_NAME_MAX];
        hpet_format_name(dev_name, idx);

        if (platform_device_register(&dev->pdev, dev_name, NULL) != 0) {
            PR_ERROR("[HPET] Failed to register platform device '%s'\n", dev_name);
            hpet_device_release(&dev->pdev.dev);
            idx++;
            continue;
        }

        idx++;
    }

    PR_OK("[HPET] Scanned %d ACPI HPET table(s).\n", (int32)idx);
}