#include "platform_bus.h"
#include "../include/printk.h"

/**
 * @file platform_bus.c
 * @brief MOS_UEFI 平台总线（platform_bus）实现（对应 drivers/base/platform_bus.c）
 *
 * 职责：
 *   1. 实现 platform_bus_match() 兼容字符串匹配算法；
 *   2. 封装 platform_device / platform_driver 注册与注销接口；
 *   3. 提供标准化的硬件资源查询接口 platform_get_resource()。
 */

/* =========================================================================
 * 1. 内部辅助函数与 Platform 总线匹配算法
 * ========================================================================= */

/**
 * @brief 比较两个 C 字符串是否完全相等（零外部 libc 依赖）
 */
static boolean plat_str_equal(const char8 *a, const char8 *b) {
    if (a == NULL || b == NULL) {
        return FALSE;
    }
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) {
            return FALSE;
        }
        a++;
        b++;
    }
    return (*a == *b) ? TRUE : FALSE;
}

/**
 * @brief Platform 总线专属匹配回调（由 device_core 撮合引擎在无锁上下文中调用）
 *
 * 匹配规则与优先级：
 *   1. 提取设备匹配键 dev_key：优先使用 pdev->compatible，若未填写则回退使用 dev->name；
 *   2. 若驱动声明了 match_table[]（以 NULL 结尾），则逐项比对 dev_key 是否命中；
 *   3. 若驱动未提供 match_table[]，则直接比对 dev_key 与驱动名 drv->name。
 *
 * @param dev 挂在 platform_bus 上的设备节点
 * @param drv 注册在 platform_bus 上的驱动对象
 * @return boolean 匹配命中返回 TRUE，否则返回 FALSE
 */
static boolean platform_bus_match(device_t *dev, driver_t *drv) {
    if (dev == NULL || drv == NULL) {
        return FALSE;
    }

    platform_device_t *pdev = CONTAINER_OF(dev, platform_device_t, dev);
    platform_driver_t *pdrv = CONTAINER_OF(drv, platform_driver_t, drv);

    const char8 *dev_key = (pdev->compatible != NULL && pdev->compatible[0] != '\0')
                         ? pdev->compatible
                         : dev->name;

    /* 1. 优先遍历驱动兼容表（支持同一驱动匹配多种硬件变体） */
    if (pdrv->match_table != NULL) {
        for (uint32 i = 0U; pdrv->match_table[i] != NULL; i++) {
            if (plat_str_equal(dev_key, pdrv->match_table[i]) == TRUE) {
                return TRUE;
            }
        }
        return FALSE;
    }

    /* 2. 兜底回退：按名称精确匹配 */
    return plat_str_equal(dev_key, drv->name);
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
    .shutdown = NULL
};

/* =========================================================================
 * 3. Platform 总线初始化、注册封装与资源查询
 * ========================================================================= */

/**
 * @brief 初始化并将 platform_bus 注册进全局总线管理器
 */
int32 platform_bus_init(void) {
    return bus_register(&platform_bus);
}

/**
 * @brief 注册平台设备至 platform_bus 并自动触发驱动匹配绑定
 *
 * 细节保护：
 *   device_init_struct() 会将 dev->release 与 dev->numa_node 重置为默认值，
 *   因此本函数会先暂存调用方预先设置的 release 析构回调，初始化完毕后再安全回填，
 *   确保即便 probe() 内部发生异常或立即注销，对象析构回调也始终有效。
 */
int32 platform_device_register(platform_device_t *pdev, const char8 *name, device_t *parent) {
    if (pdev == NULL || name == NULL || name[0] == '\0') {
        PR_ERROR("[PLATFORM] platform_device_register failed: invalid args.\n");
        return -1;
    }

    void (*saved_release)(device_t *dev) = pdev->dev.release;
    device_init_struct(&pdev->dev, name, parent, &platform_bus);
    pdev->dev.release = saved_release;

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