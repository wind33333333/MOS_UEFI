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
 * @brief 轻量字节拷贝（零外部 libc 依赖，用于拷贝 resources 与 platform_data）
 */
static void plat_mem_copy(void *dst, const void *src, uint64 len) {
    uint8       *d = (uint8 *)dst;
    const uint8 *s = (const uint8 *)src;
    for (uint64 i = 0ULL; i < len; i++) {
        d[i] = s[i];
    }
}

/**
 * @brief 将字节偏移向上对齐至 8 字节边界（保证拷贝后的 platform_data 满足 64 位自然对齐）
 */
static inline uint64 plat_align_up8(uint64 val) {
    return (val + 7ULL) & ~7ULL;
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
 * @return boolean 匹配命中返回 TRUE，否则返回 FALSE
 */
static boolean platform_bus_match(device_t *dev, driver_t *drv) {
    if (dev == NULL || drv == NULL) {
        return FALSE;
    }

    platform_device_t *pdev = to_platform_device(dev);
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
 * @brief 单次连续分配标准平台设备及其资源数组与只读平台元数据
 *
 * 连续内存布局（全部按 8 字节边界自然对齐）：
 *   [ platform_device_t | dev_resource_t[num_resources] | platform_data (plat_data_size) ]
 */
platform_device_t *platform_device_alloc(const char8          *compatible,
                                         const dev_resource_t *resources,
                                         uint32                num_resources,
                                         const void           *plat_data,
                                         uint64                plat_data_size) {
    uint64 head_size  = plat_align_up8((uint64)sizeof(platform_device_t));
    uint64 res_bytes  = (resources != NULL && num_resources > 0U)
                      ? plat_align_up8((uint64)num_resources * (uint64)sizeof(dev_resource_t))
                      : 0ULL;
    uint64 data_bytes = (plat_data != NULL && plat_data_size > 0ULL)
                      ? plat_align_up8(plat_data_size)
                      : 0ULL;

    uint64 total_size = head_size + res_bytes + data_bytes;
    uint8 *raw        = (uint8 *)kzalloc(total_size);
    if (raw == NULL) {
        PR_ERROR("[PLATFORM] platform_device_alloc kzalloc failed (%ld bytes)\n",
                 (int64)total_size);
        return NULL;
    }

    platform_device_t *pdev = (platform_device_t *)raw;
    pdev->compatible  = compatible;
    pdev->dev.release = platform_device_default_release;

    /* 1. 拷贝硬件资源描述符数组至设备头之后 */
    if (res_bytes > 0ULL) {
        dev_resource_t *res_dst = (dev_resource_t *)(raw + head_size);
        plat_mem_copy(res_dst, resources, (uint64)num_resources * (uint64)sizeof(dev_resource_t));
        pdev->resources     = res_dst;
        pdev->num_resources = num_resources;
    }

    /* 2. 拷贝固件只读平台元数据至资源数组之后 */
    if (data_bytes > 0ULL) {
        void *data_dst = (void *)(raw + head_size + res_bytes);
        plat_mem_copy(data_dst, plat_data, plat_data_size);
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
 * @brief 注册平台设备至 platform_bus 并自动触发驱动匹配绑定
 *
 * 细节保护：
 *   device_init_struct() 会将 dev->release 重置为 NULL，因此本函数先暂存
 *   platform_device_alloc()（或调用方）预先设置的 release 析构回调，初始化完毕后安全回填，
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