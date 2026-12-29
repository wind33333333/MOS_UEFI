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
 * 组合继承模型：
 *   - platform_device_t 内嵌 device_t，并扩展 compatible 字符串与标准资源数组；
 *   - platform_driver_t 内嵌 driver_t，并扩展以 NULL 结尾的 compatible 匹配表；
 *   - 具体外设（如 ioapic_device_t / hpet_device_t）再内嵌 platform_device_t，
 *     在 probe() 中通过 CONTAINER_OF 逐层还原为具体设备指针。
 */

/* =========================================================================
 * 1. Platform 总线设备与驱动描述符
 * ========================================================================= */

/**
 * @brief 平台总线设备描述符（组合继承 device_t）
 */
typedef struct {
    device_t        dev;           /* 内嵌通用设备基类（挂接树、总线、功能类与 DAG 依赖边） */
    const char8    *compatible;    /* 平台兼容标识字符串（如 "x86,ioapic", "x86,hpet", "ns16550a"） */
    dev_resource_t *resources;     /* 指向该设备拥有的硬件资源数组（MMIO / IO Port / IRQ） */
    uint32          num_resources; /* resources 数组的有效条目总数 */
    void           *platform_data; /* 可选：固件表解析出的附加平台只读元数据 */
} platform_device_t;

/**
 * @brief 平台总线驱动描述符（组合继承 driver_t）
 */
typedef struct {
    driver_t            drv;         /* 内嵌通用驱动基类（包含 probe/remove/suspend/resume/shutdown） */
    const char8 *const *match_table; /* 以 NULL 结尾的 compatible 字符串匹配表（可置 NULL 退回按名匹配） */
} platform_driver_t;

/** 全局唯一平台总线实例（在 platform_bus.c 中定义，由 device_core_init() 注册） */
extern bus_t platform_bus;

/* =========================================================================
 * 2. Platform 总线对外 API
 * ========================================================================= */

/** 将 platform_bus 注册进 device_core 全局总线管理器（成功返回 0，失败返回 -1） */
int32 platform_bus_init(void);

/**
 * @brief 初始化并注册平台设备至 platform_bus（自动挂载设备树并触发 match -> probe）
 *
 * @param pdev   已填充 compatible / resources / num_resources（及可选 dev.release）的平台设备
 * @param name   设备实例名（如 "ioapic0", "hpet0"）
 * @param parent 父设备指针（传 NULL 自动挂载在全局虚拟根 root 下）
 * @return int32 注册成功返回 0，参数非法或注册失败返回 -1
 * @note  本函数会自动保留调用方在 pdev->dev.release 中预先设置的析构回调，防止被清零。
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