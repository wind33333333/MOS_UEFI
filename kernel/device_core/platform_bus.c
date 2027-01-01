#include "platform_bus.h"
#include "../include/printk.h"
#include "../include/slub.h"

/**
 * @file platform_bus.c
 * @brief MOS_UEFI 平台总线（platform_bus）实现（对应 drivers/base/platform_bus.c）
 *
 * 职责：
 *   1. 实现 platform_bus_match() 兼容字符串匹配算法；
 *   2. 提供 platform_device_alloc() / platform_device_free() 单次连续内存工厂，
 *      让 ACPI 枚举层无需再自定义第 3 层设备结构体或手写 release 回调；
 *   3. 封装 platform_device / platform_driver 注册与注销接口；
 *   4. 提供标准化的硬件资源查询接口 platform_get_resource()。
 */


/**
 * @brief 将字节偏移向上对齐至 8 字节边界（保证拷贝后的 platform_data 满足 64 位自然对齐）
 */
static inline uint64 plat_align_up8(uint64 val) {
    return align_up(val,8);
}

/**
 * @brief 默认平台设备析构回调（由 platform_device_alloc 自动绑定）
 *
 * 当设备 ref_count 原子归零时调用，一键释放包含设备头、resources[] 与 platform_data 的整块内存。
 * 注意：驱动私有状态（driver_data）已在 device_unbind_driver() -> remove() 阶段独立释放。
 */
static void platform_device_default_release(device_t *dev) {
    platform_device_t *pdev = to_platform_device(dev);
    if (pdev != NULL) {
        kfree(pdev);
    }
}

/**
 * @brief Platform 总线专属匹配回调（由 device_core 撮合引擎在无锁上下文中调用）
 *
 * 匹配规则与优先级：
 *   1. 提取设备匹配键 dev_key：优先使用 pdev->compatible，若未填写则回退使用 dev->name；
 *   2. 若驱动声明了 match_table[]（以 NULL 结尾），则逐项比对 dev_key 是否命中；
 *   3. 若驱动未提供 match_table[]，则直接比对 dev_key 与驱动名 drv->name。
 *
 * @param dev 挂在 platform_bus 上的设备节点（仅做一次 CONTAINER_OF 还原为第 2 层 platform_device_t）
 * @param drv 注册在 platform_bus 上的驱动对象
 * @return bool 匹配命中返回 TRUE，否则返回 FALSE
 */
static bool platform_bus_match(device_t *dev, driver_t *drv) {
    if (dev == NULL || drv == NULL) {
        return FALSE;
    }

    platform_device_t *pdev = to_platform_device(dev);
    platform_driver_t *pdrv = to_platform_driver(drv);

    const char *dev_key = (pdev->compatible != NULL && pdev->compatible[0] != '\0')
                         ? pdev->compatible
                         : dev->name;

    /* 1. 优先遍历驱动兼容表（支持同一驱动匹配多种硬件变体） */
    if (pdrv->match_table != NULL) {
        for (uint32 i = 0U; pdrv->match_table[i] != NULL; i++) {
            if (dev_str_equal(dev_key, pdrv->match_table[i]) == TRUE) {
                return TRUE;
            }
        }
        return FALSE;
    }

    /* 2. 兜底回退：按名称精确匹配 */
    return dev_str_equal(dev_key, drv->name);
}

/* =========================================================================
 * 2. 全局唯一 Platform 总线对象
 * ========================================================================= */

bus_t platform_bus = {
    .name     = "platform",
    .lock     = 0U,
    .match    = platform_bus_match,
    .probe    = NULL, /* 无需总线级前置配置，核心层直接透传调用具体驱动的 probe() */
    .remove   = NULL, /* 核心层直接透传调用具体驱动的 remove() */
    .suspend  = NULL, /* 无需总线级电源状态切换，核心层直接透传调用驱动 suspend() */
    .resume   = NULL, /* 无需总线级电源状态切换，核心层直接透传调用驱动 resume() */
    .shutdown = NULL
};

/* =========================================================================
 * 3. Platform 总线初始化、设备工厂分配与注册封装
 * ========================================================================= */

/**
 * @brief 初始化并将 platform_bus 注册进全局总线管理器
 */
int32 platform_bus_init(void) {
    return bus_register(&platform_bus);
}

/**
 * @brief 工厂构造并完整初始化标准平台设备（单次连续内存布局）
 *
 * 连续内存布局（全部按 8 字节边界自然对齐）：
 *   [ platform_device_t | dev_resource_t[num_resources] | platform_data (plat_data_size) ]
 *
 * 初始化顺序保证：
 *   先调用 device_init_struct() 清零并建立通用基类不变式（ref_count = 1、哨兵链表初始化、
 *   state = DEV_STATE_UNREGISTERED、bus = &platform_bus），随后再设置 dev.release 回调，
 *   从而彻底避免注册阶段重复初始化冲掉析构回调的问题。
 */
platform_device_t *platform_device_alloc(const platform_device_info_t *info) {
    if (info == NULL || info->name == NULL || info->name[0] == '\0') {
        PR_ERROR("[PLATFORM] platform_device_alloc failed: null info or empty device name.\n");
        return NULL;
    }

    uint64 head_size  = plat_align_up8((uint64)sizeof(platform_device_t));
    uint64 res_bytes  = (info->resources != NULL && info->num_resources > 0U)
                      ? plat_align_up8((uint64)info->num_resources * (uint64)sizeof(dev_resource_t))
                      : 0ULL;
    uint64 data_bytes = (info->plat_data != NULL && info->plat_data_size > 0ULL)
                      ? plat_align_up8(info->plat_data_size)
                      : 0ULL;

    uint64 total_size = head_size + res_bytes + data_bytes;
    uint8 *raw        = (uint8 *)kzalloc(total_size);
    if (raw == NULL) {
        PR_ERROR("[PLATFORM] platform_device_alloc kzalloc failed (%ld bytes)\n",
                 (int64)total_size);
        return NULL;
    }

    platform_device_t *pdev = (platform_device_t *)raw;

    /* 1. 构造通用设备基类（设置名称、父指针、platform_bus 归属、ref_count=1 及全部链表头） */
    device_init_struct(&pdev->dev, info->name, info->parent, &platform_bus);

    /* 2. 绑定默认析构回调（放在 device_init_struct 之后，防止被重置为 NULL） */
    pdev->dev.release = platform_device_default_release;
    pdev->compatible  = info->compatible;

    /* 3. 深拷贝硬件资源描述符数组至设备头之后 */
    if (res_bytes > 0ULL) {
        dev_resource_t *res_dst = (dev_resource_t *)(raw + head_size);
        asm_mem_cpy(res_dst,
                      info->resources,
                      (uint64)info->num_resources * (uint64)sizeof(dev_resource_t));
        pdev->resources     = res_dst;
        pdev->num_resources = info->num_resources;
    }

    /* 4. 深拷贝固件只读平台元数据至资源数组之后 */
    if (data_bytes > 0ULL) {
        void *data_dst = (void *)(raw + head_size + res_bytes);
        asm_mem_cpy(data_dst, info->plat_data, info->plat_data_size);
        pdev->platform_data = data_dst;
    }

    return pdev;
}

/**
 * @brief 释放尚未注册的 platform_device_t（仅用于 register 失败前的错误回滚路径）
 */
void platform_device_free(platform_device_t *pdev) {
    if (pdev != NULL) {
        kfree(pdev);
    }
}

/**
 * @brief 纯注册入口：将已构造完成的平台设备注册至设备树与 platform_bus 并触发驱动匹配
 *
 * @note  调用前 pdev 必须已由 platform_device_alloc() 完成构造（含名称与 platform_bus 归属）；
 *        本函数不做任何结构体重置操作，直接透传给 device_register()。
 */
int32 platform_device_register(platform_device_t *pdev) {
    if (pdev == NULL || pdev->dev.name[0] == '\0' || pdev->dev.bus != &platform_bus) {
        PR_ERROR("[PLATFORM] platform_device_register failed: uninitialized or non-platform device.\n");
        return -1;
    }

    return device_register(&pdev->dev);
}

/**
 * @brief 注销平台设备（内部自动级联清理子树、DAG 边、功能类并调用 remove）
 */
void platform_device_unregister(platform_device_t *pdev) {
    if (pdev == NULL) {
        return;
    }
    device_unregister(&pdev->dev);
}

/**
 * @brief 注册平台驱动至 platform_bus（自动绑定总线上已存在的兼容平台设备）
 */
int32 platform_driver_register(platform_driver_t *pdrv) {
    if (pdrv == NULL || pdrv->drv.name == NULL) {
        PR_ERROR("[PLATFORM] platform_driver_register failed: invalid args.\n");
        return -1;
    }

    pdrv->drv.bus = &platform_bus;
    return driver_register(&pdrv->drv);
}

/**
 * @brief 注销平台驱动并自动解绑其名下所有平台设备
 */
void platform_driver_unregister(platform_driver_t *pdrv) {
    if (pdrv == NULL) {
        return;
    }
    driver_unregister(&pdrv->drv);
}

/**
 * @brief 按资源类型与同类序号查找平台设备的硬件资源描述符
 */
const dev_resource_t *platform_get_resource(const platform_device_t *pdev,
                                            dev_resource_type_t      type,
                                            uint32                   index) {
    if (pdev == NULL || pdev->resources == NULL) {
        return NULL;
    }

    uint32 matched = 0U;
    for (uint32 i = 0U; i < pdev->num_resources; i++) {
        if (pdev->resources[i].type == type) {
            if (matched == index) {
                return &pdev->resources[i];
            }
            matched++;
        }
    }

    return NULL;
}