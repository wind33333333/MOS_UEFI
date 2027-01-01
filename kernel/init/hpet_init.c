#include "../x64/acpi.h"
#include "../include/moslib.h"
#include "../drivers/hpet/hpet.h"
#include "../include/printk.h"

/**
 * @file hpet_init.c
 * @brief HPET 子系统启动枚举与平台设备注册入口（对应 init/hpet_init.c）
 *
 * 2 层继承 + driver_data 组合模型下的职责边界（彻底剥离硬件探测细节）：
 *   - 本文件（枚举层）只负责：
 *     1. 注册 hpet_driver 到 platform_bus；
 *     2. 按索引 0, 1, 2... 单遍拉取 ACPI HPET 静态表，提取 MMIO 物理地址、hpet_number 与
 *        minimum_tick，通过 platform_device_info_t + platform_device_alloc() 完整构造标准
 *        platform_device_t，再调用纯注册入口 platform_device_register(pdev) 完成入树与驱动匹配。
 *   - 本文件不再依赖 vmalloc/slub/cpu_info，不触碰 MMIO 映射与通道位图分配；
 *     所有硬件探测、柔性数组 timers[] 分配、DAG 依赖建立与时钟源注册均在 hpet.c 的
 *     hpet_plat_probe() 中完成。
 */

/* =========================================================================
 * 1. 内部辅助：极简实例命名
 * ========================================================================= */

/**
 * @brief 生成可读实例名（如 "hpet0", "hpet1"，零 snprintf 依赖）
 */
static void hpet_format_name(char *buf, uint32 idx) {
    const char *prefix = "hpet";
    uint32 p = 0U;
    while (prefix[p] != '\0') {
        buf[p] = prefix[p];
        p++;
    }
    if (idx < 10U) {
        buf[p++] = (char)('0' + idx);
    } else {
        buf[p++] = (char)('0' + ((idx / 10U) % 10U));
        buf[p++] = (char)('0' + (idx % 10U));
    }
    buf[p] = '\0';
}

/* =========================================================================
 * 2. HPET 子系统初始化入口
 * ========================================================================= */

/**
 * @brief 初始化 HPET 子系统（注册平台驱动 + 单遍扫描 ACPI HPET 表构造并注册标准 platform_device_t）
 *
 * 前置依赖：acpi_init()、cpu_init()、slub_init()、vmalloc_init()、device_core_init()、
 *           ioapic_init()（若后于 HPET 注册，hpet_plat_probe() 会自动返回 DEV_ERR_PROBE_DEFER 延迟探测）。
 */
void hpet_init(void) {
    /* 1. 先注册 hpet_driver 到 platform_bus（随后每注册一颗设备即立刻自动 match -> probe） */
    if (platform_driver_register(&hpet_driver) != 0) {
        PR_ERROR("[HPET] Failed to register hpet_driver on platform_bus.\n");
        return;
    }

    /* 2. 单遍扫描全部 ACPI HPET 表，组装标准 platform_device_t 并注册到 platform_bus */
    uint32 idx = 0U;
    for (;;) {
        const hpet_t *hpet_table = (const hpet_t *)acpi_get_table(ACPI_SIG_HPET, idx);
        if (hpet_table == NULL) {
            break;
        }

        uint64 phys_addr = hpet_table->acpi_generic_address.address;
        if (phys_addr == 0ULL) {
            PR_ERROR("[HPET] ACPI HPET#%d reported invalid MMIO PA=0, skipping.\n",
                     (int32)hpet_table->hpet_number);
            idx++;
            continue;
        }

        /* 2.1 生成设备实例名（如 "hpet0"） */
        char dev_name[DEVICE_NAME_MAX];
        hpet_format_name(dev_name, idx);

        /* 2.2 打包标准 MMIO 物理资源描述符（4 KB 非缓存寄存器窗口） */
        dev_resource_t mmio_res = {
            .type  = DEV_RES_MMIO,
            .flags = 0U,
            .start = phys_addr,
            .end   = phys_addr + 4095ULL,
            .name  = "hpet-mmio"
        };

        /* 2.3 打包 ACPI HPET 只读平台元数据（由 platform_device_alloc 深拷贝保存） */
        hpet_plat_data_t pdata = {
            .hpet_number  = hpet_table->hpet_number,
            .minimum_tick = hpet_table->minimum_tick
        };

        /* 2.4 填写平台设备构造描述符（parent 省略默认 NULL，注册时自动挂入 root） */
        platform_device_info_t info = {
            .name           = dev_name,
            .compatible     = HPET_COMPATIBLE_STR,
            .resources      = &mmio_res,
            .num_resources  = 1U,
            .plat_data      = &pdata,
            .plat_data_size = sizeof(pdata)
        };

        /* 2.5 工厂构造：单次连续分配并完整初始化 platform_device_t（自带默认 release） */
        platform_device_t *pdev = platform_device_alloc(&info);
        if (pdev == NULL) {
            PR_ERROR("PANIC: [HPET] platform_device_alloc failed for HPET#%d\n",
                     (int32)hpet_table->hpet_number);
            while (1) asm_hlt();
        }

        /* 2.6 纯注册至 platform_bus，自动触发 hpet_plat_probe() */
        if (platform_device_register(pdev) != 0) {
            PR_ERROR("[HPET] Failed to register platform device '%s'\n", dev_name);
            platform_device_free(pdev);
            idx++;
            continue;
        }

        idx++;
    }

    PR_OK("[HPET] Scanned %d ACPI HPET table(s).\n", (int32)idx);
}