#include "../x64/acpi.h"
#include "../include/printk.h"
#include "../include/ioapic.h"

/**
 * @file ioapic_init.c
 * @brief IOAPIC 子系统启动枚举与平台设备注册入口（对应 init/ioapic_init.c）
 *
 * 2 层继承 + driver_data 组合模型下的职责边界（极其清爽）：
 *   - 本文件（枚举层）只做两件事：
 *     1. 安全禁用传统双 8259A PIC 与 8254 PIT，并注册 ioapic_driver 到 platform_bus；
 *     2. 单遍扫描 ACPI MADT 中的全部 IOAPIC 条目，仅提取固件描述的物理地址、ID 与 GSI 基址，
 *        通过 platform_device_info_t + platform_device_alloc() 完整构造标准 platform_device_t，
 *        再调用纯注册入口 platform_device_register(pdev) 入树并触发驱动探测。
 *   - 本文件完全不触碰 MMIO 映射、不读硬件版本寄存器、不感知 shadow_rtes[] 等驱动私有细节；
 *     所有硬件探测与驱动私有对象分配全部延后至 ioapic.c 的 ioapic_plat_probe() 中完成。
 */

/* =========================================================================
 * 1. 内部辅助：极简实例命名
 * ========================================================================= */

/**
 * @brief 生成可读实例名（如 "ioapic0", "ioapic1"，零 snprintf 依赖）
 */
static void ioapic_format_name(char *buf, uint32 idx) {
    const char *prefix = "ioapic";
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
 * 2. IOAPIC 子系统初始化入口
 * ========================================================================= */

/**
 * @brief 初始化 IOAPIC 子系统（注册平台驱动 + 单遍扫描 MADT 构造并注册标准 platform_device_t）
 *
 * 前置依赖：acpi_init()、slub_init()、vmalloc_init()、device_core_init() 均已完成。
 */
void ioapic_init(void) {
    /* 1. 优先处理传统 8259A PIC 与 8254 PIT（内部自动核查 MADT PCAT_COMPAT 标志） */
    _8259A_8254_disable();

    /* 2. 先注册 ioapic_driver 到 platform_bus（随后每次注册设备都会立刻自动 match -> probe） */
    if (platform_driver_register(&ioapic_driver) != 0) {
        PR_ERROR("[IOAPIC] Failed to register ioapic_driver on platform_bus.\n");
        return;
    }

    /* 3. 单遍扫描 ACPI MADT 中所有 IOAPIC 条目，纯固件元数据组装为通用 platform_device_t */
    uint32 idx = 0U;

    ACPI_FOR_EACH_SUBTABLE(ACPI_SIG_APIC, MADT_TYPE_IOAPIC, ioapic_entry_t, e) {
        uint64 phys_addr = (uint64)e->ioapic_address;
        if (phys_addr == 0ULL) {
            PR_ERROR("[IOAPIC] MADT reported invalid IOAPIC PA=0 (id=%d), skipping.\n",
                     (int32)e->ioapic_id);
            continue;
        }

        /* 3.1 生成设备实例名（如 "ioapic0"） */
        char dev_name[DEVICE_NAME_MAX];
        ioapic_format_name(dev_name, idx);

        /* 3.2 打包标准 MMIO 物理资源描述符（4 KB 窗口） */
        dev_resource_t mmio_res = {
            .type  = DEV_RES_MMIO,
            .flags = 0U,
            .start = phys_addr,
            .end   = phys_addr + 4095ULL,
            .name  = "ioapic-mmio"
        };

        /* 3.3 打包 ACPI MADT 只读平台元数据（由 platform_device_alloc 深拷贝保存） */
        ioapic_plat_data_t pdata = {
            .id       = e->ioapic_id,
            .gsi_base = e->global_system_interrupt_base
        };

        /* 3.4 填写平台设备构造描述符（parent 省略默认 NULL，注册时自动挂入 root） */
        platform_device_info_t info = {
            .name           = dev_name,
            .compatible     = IOAPIC_COMPATIBLE_STR,
            .resources      = &mmio_res,
            .num_resources  = 1U,
            .plat_data      = &pdata,
            .plat_data_size = sizeof(pdata)
        };

        /* 3.5 工厂构造：单次连续分配并完整初始化 platform_device_t（自带默认 release） */
        platform_device_t *pdev = platform_device_alloc(&info);
        if (pdev == NULL) {
            PR_ERROR("PANIC: [IOAPIC] platform_device_alloc failed for IOAPIC id=%d\n",
                     (int32)e->ioapic_id);
            while (1) asm_hlt();
        }

        /* 3.6 纯注册至 platform_bus，自动触发 ioapic_plat_probe() */
        if (platform_device_register(pdev) != 0) {
            PR_ERROR("[IOAPIC] Failed to register platform device '%s'\n", dev_name);
            platform_device_free(pdev);
            continue;
        }

        idx++;
    }

    PR_OK("[IOAPIC] Registered %d IOAPIC platform device(s).\n", (int32)idx);
}