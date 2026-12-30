#include "device_core.h"
#include "platform_bus.h"
#include "../include/printk.h"

/**
 * @file device_core_init.c
 * @brief MOS_UEFI 设备模型子系统启动初始化模块（对应 init/device_core_init.c）
 *
 * 职责划分（严格遵循三文件分离与“2 层继承 + driver_data 组合”原则）：
 *   - drivers/base/device_core.{h,c}  ：第 1 层机制核心（设备树、总线撮合、功能类、DAG 依赖图）；
 *   - drivers/base/platform_bus.{h,c} ：第 2 层总线设备（platform_device_t 内嵌 device_t）；
 *   - init/device_core_init.c         ：策略与装配层（定义全局内置功能类并按序注册总线）。
 *
 * 推荐内核启动调用链：
 *   acpi_init() -> slub_init() / vmalloc_init() -> device_core_init()
 *   -> ioapic_init() -> hpet_init() -> [后续 pcie_init() / usb_init() ...]
 */

/* =========================================================================
 * 1. 系统内置跨总线功能设备类（device_class_t）全局实例
 *
 * 说明：
 *   这些功能类面向内核上层子系统（中断核心、时间核心、VFS/块层、网络栈、输入子系统），
 *   与底层物理总线（platform / pcie / usb / acpi）完全正交。
 *   具体驱动在 probe() 完成私有上下文（driver_data）初始化后，将设备挂入对应功能类。
 * ========================================================================= */

/** 中断控制器类：聚合多颗 IOAPIC（以及未来可能接入的其他平台中断控制器） */
device_class_t g_irqchip_class = { .name = "irqchip" };

/** 高精度时钟与定时控制器类：聚合 HPET 等平台时钟硬件 */
device_class_t g_clock_class   = { .name = "clock"   };

/** 块存储设备类：未来跨总线聚合 PCIe NVMe、USB U 盘、VirtIO-Blk、RAMDisk */
device_class_t g_block_class   = { .name = "block"   };

/** 网络接口设备类：未来跨总线聚合 PCIe 以太网卡、Wi-Fi、USB 网卡 */
device_class_t g_net_class     = { .name = "net"     };

/** 输入设备类：未来跨总线聚合 USB 键鼠、I2C 触控板、ACPI 电源键/合盖开关 */
device_class_t g_input_class   = { .name = "input"   };

/* =========================================================================
 * 2. 设备模型子系统总初始化入口
 * ========================================================================= */

device_core_mgr_t g_dev_core;

/* =========================================================================
 * 2. 核心表初始化与根节点获取
 * ========================================================================= */

/**
 * @brief 初始化全局设备树虚拟根节点与各类全局哨兵链表（零动态分配）
 */
static void device_core_setup(void) {

    g_dev_core.lock  = 0U;
    g_dev_core.dag_link_count = 0U;
    g_dev_core.next_device_id = 1U;

    g_dev_core.defer_running    = FALSE;
    g_dev_core.defer_progressed = FALSE;

    list_head_init(&g_dev_core.bus_list);
    list_head_init(&g_dev_core.class_list);
    list_head_init(&g_dev_core.device_all_list);
    list_head_init(&g_dev_core.deferred_probe_list);

    /* 构造常驻虚拟根节点 root（不归属任何总线，永不注销、永不释放） */
    asm_strscpy(g_dev_core.root_device.name, "root", DEVICE_NAME_MAX);
    g_dev_core.root_device.id           = 0U;
    g_dev_core.root_device.state        = DEV_STATE_REGISTERED;
    g_dev_core.root_device.pm_mark      = 0U;
    g_dev_core.root_device.lock         = 0U;
    g_dev_core.root_device.ref_count    = 1U;
    g_dev_core.root_device.parent       = NULL;
    g_dev_core.root_device.bus          = NULL;
    g_dev_core.root_device.driver       = NULL;
    g_dev_core.root_device.dev_class    = NULL;
    g_dev_core.root_device.numa_node    = DEV_NUMA_NONE;
    g_dev_core.root_device.iommu_domain = NULL;
    g_dev_core.root_device.driver_data  = NULL;
    g_dev_core.root_device.release      = NULL;

    list_head_init(&g_dev_core.root_device.children);
    list_head_init(&g_dev_core.root_device.sibling);
    list_head_init(&g_dev_core.root_device.bus_node);
    list_head_init(&g_dev_core.root_device.class_node);
    list_head_init(&g_dev_core.root_device.links_to_suppliers);
    list_head_init(&g_dev_core.root_device.links_to_consumers);
    list_head_init(&g_dev_core.root_device.all_node);
    list_head_init(&g_dev_core.root_device.deferred_node);

}

/**
 * @brief 初始化全局设备树、内置 platform_bus 与 5 个核心跨总线功能设备类
 *
 * 执行步骤：
 *   1. device_core_setup() 初始化虚拟根节点 root_dev 及各全局链表（零堆分配）；
 *   2. platform_bus_init() 注册主板平台总线，供 IOAPIC / HPET / UART / IOMMU 挂载；
 *   3. 依次注册 irqchip / clock / block / net / input 五个基础功能类。
 *
 * 后续横向扩展只需在此追加总线注册（如 pcie_bus_init()、usb_bus_init()、acpi_bus_init()），
 * 无需修改 device_core.c 核心代码。
 */
void device_core_init(void) {
    /* 1. 初始化全局设备树虚拟根节点及总线/功能类/DAG 总表 */
    device_core_setup();

    /* 2. 注册内置平台总线 platform_bus */
    if (platform_bus_init() != 0) {
        PR_ERROR("[DEV] Failed to register platform_bus.\n");
    }

    /* 3. 注册跨总线基础功能设备类 */
    (void)device_class_register(&g_irqchip_class);
    (void)device_class_register(&g_clock_class);
    (void)device_class_register(&g_block_class);
    (void)device_class_register(&g_net_class);
    (void)device_class_register(&g_input_class);

    PR_OK("[DEV] Device Tree, DAG & Bus Core ready (platform_bus + 5 core classes).\n");
}