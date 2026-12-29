#pragma once

#include "device_core.h"

/**
 * @file platform_bus.h
 * @brief MOS_UEFI 平台总线（platform_bus）头文件（对应 drivers/base/platform_bus.h）
 *
 * 适用硬件范畴：
 *   不存在硬件自发现协议（不同于 PCIe 配置空间或 USB 描述符）、由 ACPI 静态表
 *   （MADT / HPET / SPCR / DMAR / IVRS）或主板固定地址描述的片上/芯片组控制器，
 *   例如 IOAPIC、HPET、16550 UART 串口、Intel VT-d / AMD-Vi IOMMU 等。
 *
 * 2 层继承 + driver_data 组合模型（严格对齐 Linux platform_device / platform_driver）：
 *   - 第 1 层（通用基类）：device_t（含拓扑树、总线、功能类、DAG 与 driver_data）；
 *   - 第 2 层（总线设备）：platform_device_t 内嵌 device_t，并携带 compatible、resources 与
 *     固件只读元数据 platform_data；
 *   - 驱动私有状态（组合，不再继承第 3 层）：具体驱动在 probe() 中独立分配私有结构体
 *     （如 ioapic_device_t / hpet_device_t），经 platform_set_drvdata(pdev, priv) 挂载，
 *     并在 remove() 中独立释放。
 *
 * 优势：
 *   1. 枚举层（如 ioapic_init.c / hpet_init.c）只需构造标准的 platform_device_t，
 *      无需了解驱动内部数据结构或提前做 MMIO 寄存器探测；
 *   2. 物理设备生命周期与驱动私有状态生命周期彻底解耦，probe 失败或热卸载驱动不会破坏设备节点。
 */

/* =========================================================================
 * 1. Platform 总线设备与驱动描述符（第 2 层总线抽象）
 * ========================================================================= */

/**
 * @brief 平台总线设备描述符（组合继承第 1 层 device_t）
 */
typedef struct {
    device_t        dev;           /* 内嵌通用设备基类（挂接树、总线、功能类与 DAG 依赖边） */
    const char8    *compatible;    /* 平台兼容标识字符串（如 "x86,ioapic", "x86,hpet", "ns16550a"） */
    dev_resource_t *resources;     /* 指向该设备拥有的硬件资源数组（MMIO / IO Port / IRQ） */
    uint32          num_resources; /* resources 数组的有效条目总数 */
    void           *platform_data; /* 可选：固件表解析出的只读平台元数据（如 IOAPIC gsi_base） */
} platform_device_t;

/**
 * @brief 平台总线驱动描述符（组合继承第 1 层 driver_t）
 */
typedef struct {
    driver_t            drv;         /* 内嵌通用驱动基类（包含 probe/remove/suspend/resume/shutdown） */
    const char8 *const *match_table; /* 以 NULL 结尾的 compatible 字符串匹配表（可置 NULL 退回按名匹配） */
} platform_driver_t;

/** 全局唯一平台总线实例（在 platform_bus.c 中定义，由 device_core_init() 注册） */
extern bus_t platform_bus;

/* =========================================================================
 * 2. Platform 总线标准内联辅助函数（对齐 Linux platform_bus 惯例）
 * ========================================================================= */

/** 由基类 device_t* 还原第 2 层 platform_device_t*（全系统仅有这一层 CONTAINER_OF） */
static inline platform_device_t *to_platform_device(device_t *dev) {
    return (dev != NULL) ? CONTAINER_OF(dev, platform_device_t, dev) : NULL;
}

/** 绑定驱动私有上下文到平台设备（本质透传 dev_set_drvdata(&pdev->dev, data)） */
static inline void platform_set_drvdata(platform_device_t *pdev, void *data) {
    if (pdev != NULL) {
        dev_set_drvdata(&pdev->dev, data);
    }
}

/** 获取平台设备已绑定的驱动私有上下文（本质透传 dev_get_drvdata(&pdev->dev)） */
static inline void *platform_get_drvdata(const platform_device_t *pdev) {
    return (pdev != NULL) ? dev_get_drvdata(&pdev->dev) : NULL;
}

/** 获取固件枚举层附带的只读平台元数据指针（platform_data） */
static inline const void *platform_get_platdata(const platform_device_t *pdev) {
    return (pdev != NULL) ? pdev->platform_data : NULL;
}

/* =========================================================================
 * 3. Platform 总线对外 API
 * ========================================================================= */

/** 将 platform_bus 注册进 device_core 全局总线管理器（成功返回 0，失败返回 -1） */
int32 platform_bus_init(void);

/**
 * @brief 工厂分配标准平台设备（单次连续内存：platform_device_t + resources[] + platform_data）
 *
 * 说明：
 *   - 将设备头、资源描述符数组、固件只读元数据拷贝到同一块连续堆内存中，减少堆碎片；
 *   - 自动绑定默认析构回调（ref_count 归零时一键 kfree 整块内存），调用方无需手写 release；
 *   - 返回后直接调用 platform_device_register() 即可入树并触发 match -> probe。
 *
 * @param compatible     平台兼容匹配字符串（指针须具静态生命周期，如 "x86,ioapic"）
 * @param resources      硬件资源描述数组（将被深拷贝，可传 NULL 且 num_resources=0）
 * @param num_resources  resources 数组条目数
 * @param plat_data      固件附加只读元数据指针（将被深拷贝，可传 NULL 且 plat_data_size=0）
 * @param plat_data_size plat_data 字节大小
 * @return platform_device_t* 分配成功返回设备指针，失败返回 NULL
 */
platform_device_t *platform_device_alloc(const char8          *compatible,
                                         const dev_resource_t *resources,
                                         uint32                num_resources,
                                         const void           *plat_data,
                                         uint64                plat_data_size);

/**
 * @brief 释放尚未注册的 platform_device_t（若已注册成功请改用 platform_device_unregister）
 */
void platform_device_free(platform_device_t *pdev);

/**
 * @brief 初始化并注册平台设备至 platform_bus（自动挂载设备树并触发 match -> probe）
 *
 * @param pdev   由 platform_device_alloc() 分配或静态构造的平台设备
 * @param name   设备实例名（如 "ioapic0", "hpet0"）
 * @param parent 父设备指针（传 NULL 自动挂载在全局虚拟根 root 下）
 * @return int32 注册成功返回 0，参数非法或注册失败返回 -1
 * @note  本函数会自动保留调用方（或 platform_device_alloc）预先设置的 dev.release 回调。
 */
int32 platform_device_register(platform_device_t *pdev, const char8 *name, device_t *parent);

/** 注销平台设备（级联卸载子设备、清理 DAG 边、摘功能类、调用 remove 并释放引用） */
void platform_device_unregister(platform_device_t *pdev);

/** 注册平台驱动至 platform_bus（自动扫描并认领总线上已存在的匹配平台设备） */
int32 platform_driver_register(platform_driver_t *pdrv);

/** 注销平台驱动（自动解绑其管辖的所有平台设备） */
void platform_driver_unregister(platform_driver_t *pdrv);

/**
 * @brief 按资源类型与同类序号查找平台设备的硬件资源描述符
 *
 * @param pdev  目标平台设备指针
 * @param type  期望的资源类型（DEV_RES_MMIO / DEV_RES_IO_PORT / DEV_RES_IRQ）
 * @param index 同类资源中的第几个（从 0 开始计数，例如取第 0 段 MMIO 窗口传 0）
 * @return const dev_resource_t* 命中返回只读资源描述符指针，未找到返回 NULL
 */
const dev_resource_t *platform_get_resource(const platform_device_t *pdev,
                                            dev_resource_type_t      type,
                                            uint32                   index);