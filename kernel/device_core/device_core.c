#include "device_core.h"
#include "../include/printk.h"
#include "../include/slub.h"

/**
 * @file device_core.c
 * @brief MOS_UEFI 全局设备树、总线撮合引擎、功能类与 DAG 电源管理核心实现
 *
 * 关键工程约束：
 *   1. device_core_setup() 零堆分配，可在内存管理就绪前或就绪后任意时机安全调用；
 *      仅在调用 device_link_add() 创建跨总线 DAG 边时才需要 kzalloc/kfree。
 *   2. 严格遵守“持锁摘游标 -> device_get() 保活 -> 放锁执行外部回调 -> device_put()”模式，
 *      彻底杜绝驱动 probe()/remove() 内部嵌套注册/注销子设备引发的自死锁。
 *   3. 全局电源管理采用双路径自适应设计：
 *      - g_dag_link_count == 0 时走免递归 O(N) 线性链表快路径（零栈深度风险）；
 *      - g_dag_link_count >  0 时自动切换三色标记 DFS 拓扑排序，同时满足树父子序与 DAG 依赖序。
 *   4. 对齐 Linux drivers/base/dd.c：probe() 失败或 remove() 解绑完成后，核心层自动清空
 *      dev->driver_data，保证“物理总线设备”与“驱动私有状态”生命周期严格解耦且无悬空指针。
 */

/* =========================================================================
 * 1. 全局核心静态状态
 * ========================================================================= */

/** 全局树结构锁：保护 g_bus_list、g_class_list、g_device_all_list、children/sibling 与 DAG 边 */
static uint32      g_dev_tree_lock   = 0U;

/** 全局已注册总线哨兵链表头（串联 bus_t.bus_node） */
static list_head_t g_bus_list;

/** 全局已注册功能设备类哨兵链表头（串联 device_class_t.class_node） */
static list_head_t g_class_list;

/**
 * 全局设备注册拓扑序哨兵链表头（串联 device_t.all_node）
 * 不变式：由于注册子设备前父设备必已入链，因此从头到尾严格满足“父先于子”，
 *         从尾到头严格满足“子先于父”（类似 Linux 电源管理 dpm_list）。
 */
static list_head_t g_device_all_list;

/** 当前活跃的跨总线 DAG 依赖边总数（为 0 时 S3 休眠/唤醒直接走免递归快路径） */
static uint32      g_dag_link_count  = 0U;

/** 全局唯一设备 ID 分配器（0 保留给虚拟根节点 g_root_device，普通设备从 1 起递增） */
static uint32      g_next_device_id  = 1U;

/** 全局设备树虚拟根节点（所有未指定父节点的顶层平台/主桥设备均挂于其下） */
static device_t    g_root_device;

/** 全局延迟探测队列（串联返回 DEV_ERR_PROBE_DEFER 的 device_t.deferred_node） */
static list_head_t g_deferred_probe_list;

/** 延迟探测队列防重入标志（由 g_dev_tree_lock 保护，避免嵌套 probe 导致递归爆栈） */
static boolean     g_defer_running      = FALSE;

/** 标记本轮是否有新设备成功绑定，供固定点迭代判断是否继续重试延迟队列 */
static boolean     g_defer_progressed   = FALSE;

/** 防重入初始化标志 */
static boolean     g_device_core_inited = FALSE;

/* 前向声明：供 device_bind_driver 与延迟探测引擎互调 */
static void device_try_attach_driver(device_t *dev);

/* =========================================================================
 * 2. 内部独立字符串辅助函数（零外部 libc 依赖）
 * ========================================================================= */

/**
 * @brief 将源字符串安全拷贝至定长目标缓冲区，始终保证末尾写入 '\0'
 *
 * @param dst     目标缓冲区
 * @param src     源字符串（可为 NULL，此时将 dst 置空串）
 * @param max_len 目标缓冲区总字节数（含结尾 '\0'）
 */
static void dev_str_copy(char8 *dst, const char8 *src, uint32 max_len) {
    if (dst == NULL || max_len == 0U) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }

    uint32 i = 0U;
    while (i + 1U < max_len && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/**
 * @brief 逐字节比较两个 C 字符串是否完全相等
 *
 * @return boolean 两串均非 NULL 且内容完全一致返回 TRUE，否则返回 FALSE
 */
static boolean dev_str_equal(const char8 *a, const char8 *b) {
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

/* =========================================================================
 * 3. 核心表初始化与根节点获取
 * ========================================================================= */

/**
 * @brief 初始化全局设备树虚拟根节点与各类全局哨兵链表（零动态分配）
 */
void device_core_setup(void) {
    if (g_device_core_inited == TRUE) {
        return;
    }

    g_dev_tree_lock  = 0U;
    g_dag_link_count = 0U;
    g_next_device_id = 1U;

    g_defer_running    = FALSE;
    g_defer_progressed = FALSE;

    list_head_init(&g_bus_list);
    list_head_init(&g_class_list);
    list_head_init(&g_device_all_list);
    list_head_init(&g_deferred_probe_list);

    /* 构造常驻虚拟根节点 root（不归属任何总线，永不注销、永不释放） */
    dev_str_copy(g_root_device.name, "root", DEVICE_NAME_MAX);
    g_root_device.id           = 0U;
    g_root_device.state        = DEV_STATE_REGISTERED;
    g_root_device.pm_mark      = 0U;
    g_root_device.lock         = 0U;
    g_root_device.ref_count    = 1U;
    g_root_device.parent       = NULL;
    g_root_device.bus          = NULL;
    g_root_device.driver       = NULL;
    g_root_device.dev_class    = NULL;
    g_root_device.numa_node    = DEV_NUMA_NONE;
    g_root_device.iommu_domain = NULL;
    g_root_device.driver_data  = NULL;
    g_root_device.release      = NULL;

    list_head_init(&g_root_device.children);
    list_head_init(&g_root_device.sibling);
    list_head_init(&g_root_device.bus_node);
    list_head_init(&g_root_device.class_node);
    list_head_init(&g_root_device.links_to_suppliers);
    list_head_init(&g_root_device.links_to_consumers);
    list_head_init(&g_root_device.all_node);
    list_head_init(&g_root_device.deferred_node);

    g_device_core_inited = TRUE;
}

/**
 * @brief 获取全局设备树虚拟根节点（若尚未初始化则自动懒初始化）
 */
device_t *device_get_root(void) {
    if (g_device_core_inited == FALSE) {
        device_core_setup();
    }
    return &g_root_device;
}

/* =========================================================================
 * 4. 原子引用计数管理（防并发热拔出 Use-After-Free）
 * ========================================================================= */

/**
 * @brief 原子递增设备引用计数（使用 ACQ_REL 内存序保证多核可见性）
 */
device_t *device_get(device_t *dev) {
    if (dev != NULL) {
        __atomic_add_fetch(&dev->ref_count, 1U, __ATOMIC_ACQ_REL);
    }
    return dev;
}

/**
 * @brief 原子递减设备引用计数；当计数归零时自动回调 dev->release(dev) 析构对象
 *
 * @note  虚拟根节点 g_root_device 永久常驻，直接忽略对其的 put 操作。
 */
void device_put(device_t *dev) {
    if (dev == NULL || dev == &g_root_device) {
        return;
    }

    /* 防御性下溢检查，避免误操作把 0 减成 0xFFFFFFFF */
    uint32 prev = __atomic_load_n(&dev->ref_count, __ATOMIC_ACQUIRE);
    if (prev == 0U) {
        PR_WARN("[DEV] device_put underflow on '%s' (id=%d)\n", dev->name, (int32)dev->id);
        return;
    }

    if (__atomic_sub_fetch(&dev->ref_count, 1U, __ATOMIC_ACQ_REL) == 0U) {
        if (dev->release != NULL) {
            dev->release(dev);
        }
    }
}

/* =========================================================================
 * 5. 总线管理：注册、按名查找与无锁安全遍历
 * ========================================================================= */

/**
 * @brief 注册一条新总线至全局总线总表 g_bus_list
 *
 * @param bus 待注册总线对象（要求名称非空且全局唯一，生命周期需常驻）
 * @return int32 注册成功返回 0；非法参数或重名返回 -1
 */
int32 bus_register(bus_t *bus) {
    if (bus == NULL || bus->name == NULL || bus->name[0] == '\0') {
        PR_ERROR("[DEV] bus_register failed: invalid bus or empty name.\n");
        return -1;
    }
    if (g_device_core_inited == FALSE) {
        device_core_setup();
    }

    uint64 irq_flags;
    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);

    /* 禁止重复注册同名总线 */
    DEV_LIST_FOR_EACH(pos, &g_bus_list) {
        bus_t *existing = CONTAINER_OF(pos, bus_t, bus_node);
        if (dev_str_equal(existing->name, bus->name) == TRUE) {
            spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
            PR_ERROR("[DEV] bus_register duplicate bus name '%s'.\n", bus->name);
            return -1;
        }
    }

    /* 初始化总线内部锁、计数器与双链表头，并尾插至全局总线表 */
    bus->lock      = 0U;
    bus->dev_count = 0U;
    bus->drv_count = 0U;
    list_head_init(&bus->devices);
    list_head_init(&bus->drivers);
    list_head_init(&bus->bus_node);

    list_add_tail(&bus->bus_node, &g_bus_list);

    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
    PR_INFO("[DEV] Bus '%s' registered.\n", bus->name);
    return 0;
}

/**
 * @brief 按总线名称查找已注册的 bus_t 指针
 */
bus_t *bus_find_by_name(const char8 *name) {
    if (name == NULL || g_device_core_inited == FALSE) {
        return NULL;
    }

    uint64 irq_flags;
    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);

    DEV_LIST_FOR_EACH(pos, &g_bus_list) {
        bus_t *bus = CONTAINER_OF(pos, bus_t, bus_node);
        if (dev_str_equal(bus->name, name) == TRUE) {
            spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
            return bus;
        }
    }

    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
    return NULL;
}

/**
 * @brief 遍历指定总线上的全部设备并执行回调函数 fn
 *
 * 并发安全设计：
 *   每次仅在持 bus->lock 下取出当前节点并递增其引用计数（device_get），随后立刻释放
 *   总线锁再调用 fn(dev, ctx)，因此回调内部可以安全执行加锁、注册设备或打印操作。
 *
 * @param bus 目标总线
 * @param fn  回调函数（返回 0 继续遍历；返回非 0 立即中止并将其作为返回值透传）
 * @param ctx 透传给 fn 的自定义上下文指针
 * @return int32 全部遍历完毕返回 0，否则返回 fn 的非 0 返回值
 */
/**
 * @brief 内部辅助（须持有 bus->lock）：在极少数并发脱链竞态下，按递增 id 找首个未访问设备
 */
static device_t *bus_find_next_by_id_locked(bus_t *bus, uint32 last_id) {
    DEV_LIST_FOR_EACH(pos, &bus->devices) {
        device_t *cand = CONTAINER_OF(pos, device_t, bus_node);
        if (cand->id > last_id) {
            return device_get(cand);
        }
    }
    return NULL;
}

int32 bus_for_each_device(bus_t *bus, int32 (*fn)(device_t *dev, void *ctx), void *ctx) {
    if (bus == NULL || fn == NULL) {
        return -1;
    }

    uint64    irq_flags;
    int32     ret       = 0;
    device_t *cur       = NULL;
    device_t *stale_put = NULL;

    /* 1. 持锁取首节点并递增引用计数 */
    spin_lock_irqsave(&bus->lock, &irq_flags);
    if (!list_empty(&bus->devices)) {
        cur = device_get(CONTAINER_OF(bus->devices.next, device_t, bus_node));
    }

    /*
     * 2. 双节点引用保活遍历（彻底消除放锁期间 next 节点被并发摘除/释放导致的 UAF）：
     *    - 放锁前同时对 cur 与 next_dev 执行 device_get()；
     *    - 重新加锁后若 next_dev 仍在链表中则 O(1) 接续；若已被并发摘除则按 last_id 回退定位，
     *      且所有 device_put() 均安排在锁外执行，避免 release() 回调在持锁期间重入。
     */
    while (cur != NULL) {
        list_head_t *next_pos = cur->bus_node.next;
        device_t    *next_dev = (next_pos != &bus->devices)
                              ? device_get(CONTAINER_OF(next_pos, device_t, bus_node))
                              : NULL;
        uint32       last_id  = cur->id;

        spin_unlock_irqrestore(&bus->lock, irq_flags);

        if (stale_put != NULL) {
            device_put(stale_put);
            stale_put = NULL;
        }

        ret = fn(cur, ctx);
        device_put(cur);

        if (ret != 0) {
            if (next_dev != NULL) {
                device_put(next_dev);
            }
            return ret;
        }

        spin_lock_irqsave(&bus->lock, &irq_flags);
        if (next_dev != NULL) {
            if (!list_empty(&next_dev->bus_node)) {
                cur = next_dev;
            } else {
                /* next_dev 在放锁窗口内被并发摘除：记为 stale_put 待锁外释放，并按 id 兜底续扫 */
                stale_put = next_dev;
                cur       = bus_find_next_by_id_locked(bus, last_id);
            }
        } else {
            cur = NULL;
        }
    }

    spin_unlock_irqrestore(&bus->lock, irq_flags);
    if (stale_put != NULL) {
        device_put(stale_put);
    }
    return 0;
}

/* =========================================================================
 * 6. 跨总线功能设备类（device_class_t）：注册、挂载、摘除与无锁遍历
 * ========================================================================= */

/**
 * @brief 注册一个跨总线功能设备类（如 irqchip / clock / block / net / input）
 */
int32 device_class_register(device_class_t *cls) {
    if (cls == NULL || cls->name == NULL || cls->name[0] == '\0') {
        PR_ERROR("[DEV] device_class_register failed: invalid class.\n");
        return -1;
    }
    if (g_device_core_inited == FALSE) {
        device_core_setup();
    }

    uint64 irq_flags;
    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);

    DEV_LIST_FOR_EACH(pos, &g_class_list) {
        device_class_t *existing = CONTAINER_OF(pos, device_class_t, class_node);
        if (dev_str_equal(existing->name, cls->name) == TRUE) {
            spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
            PR_ERROR("[DEV] device_class_register duplicate class '%s'.\n", cls->name);
            return -1;
        }
    }

    cls->lock      = 0U;
    cls->dev_count = 0U;
    list_head_init(&cls->devices);
    list_head_init(&cls->class_node);

    list_add_tail(&cls->class_node, &g_class_list);

    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
    PR_INFO("[DEV] Class '%s' registered.\n", cls->name);
    return 0;
}

/**
 * @brief 按名称查找已注册的跨总线功能类
 */
device_class_t *device_class_find_by_name(const char8 *name) {
    if (name == NULL || g_device_core_inited == FALSE) {
        return NULL;
    }

    uint64 irq_flags;
    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);

    DEV_LIST_FOR_EACH(pos, &g_class_list) {
        device_class_t *cls = CONTAINER_OF(pos, device_class_t, class_node);
        if (dev_str_equal(cls->name, name) == TRUE) {
            spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
            return cls;
        }
    }

    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
    return NULL;
}

/**
 * @brief 将设备挂入指定跨总线功能类
 *
 * 典型调用点：驱动在 probe() 完成硬件初始化后调用，将设备暴露给对应上层子系统。
 * 若 cls->dev_added() 回调返回失败，会自动回滚摘除。
 */
int32 device_attach_class(device_t *dev, device_class_t *cls) {
    if (dev == NULL || cls == NULL) {
        return -1;
    }

    uint64 irq_flags;

    /* 1. 检查是否已绑定同一功能类；若原属其他类则先执行安全摘除 */
    spin_lock_irqsave(&dev->lock, &irq_flags);
    if (dev->dev_class == cls) {
        spin_unlock_irqrestore(&dev->lock, irq_flags);
        return 0;
    }
    boolean has_old = (dev->dev_class != NULL) ? TRUE : FALSE;
    spin_unlock_irqrestore(&dev->lock, irq_flags);

    if (has_old == TRUE) {
        device_detach_class(dev);
    }

    /* 2. 挂入目标功能类横向链表（严格遵守锁序：cls->lock 不嵌套 dev->lock） */
    spin_lock_irqsave(&cls->lock, &irq_flags);
    list_head_init(&dev->class_node);
    list_add_tail(&dev->class_node, &cls->devices);
    cls->dev_count++;
    spin_unlock_irqrestore(&cls->lock, irq_flags);

    spin_lock_irqsave(&dev->lock, &irq_flags);
    dev->dev_class = cls;
    spin_unlock_irqrestore(&dev->lock, irq_flags);

    /* 3. 在无锁上下文中触发功能类通知钩子（如向 VFS 注册块设备节点） */
    if (cls->dev_added != NULL) {
        int32 ret = cls->dev_added(dev);
        if (ret != 0) {
            device_detach_class(dev);
            return ret;
        }
    }

    PR_INFO("[DEV] Attached '%s' to class '%s'\n", dev->name, cls->name);
    return 0;
}

/**
 * @brief 将设备从当前功能类摘除（设备解绑或注销时由核心层自动调用）
 */
void device_detach_class(device_t *dev) {
    if (dev == NULL) {
        return;
    }

    uint64          irq_flags;
    device_class_t *cls = NULL;

    spin_lock_irqsave(&dev->lock, &irq_flags);
    cls = dev->dev_class;
    if (cls == NULL) {
        spin_unlock_irqrestore(&dev->lock, irq_flags);
        return;
    }
    dev->dev_class = NULL;
    spin_unlock_irqrestore(&dev->lock, irq_flags);

    if (cls->dev_removed != NULL) {
        cls->dev_removed(dev);
    }

    spin_lock_irqsave(&cls->lock, &irq_flags);
    list_del(&dev->class_node);
    list_head_init(&dev->class_node);
    if (cls->dev_count > 0U) {
        cls->dev_count--;
    }
    spin_unlock_irqrestore(&cls->lock, irq_flags);
}

/**
 * @brief 无锁安全遍历指定跨总线功能类下的全部设备
 */
/**
 * @brief 内部辅助（须持有 cls->lock）：并发脱链竞态下按递增 id 找首个未访问设备
 */
static device_t *class_find_next_by_id_locked(device_class_t *cls, uint32 last_id) {
    DEV_LIST_FOR_EACH(pos, &cls->devices) {
        device_t *cand = CONTAINER_OF(pos, device_t, class_node);
        if (cand->id > last_id) {
            return device_get(cand);
        }
    }
    return NULL;
}

int32 device_class_for_each(device_class_t *cls, int32 (*fn)(device_t *dev, void *ctx), void *ctx) {
    if (cls == NULL || fn == NULL) {
        return -1;
    }

    uint64    irq_flags;
    int32     ret       = 0;
    device_t *cur       = NULL;
    device_t *stale_put = NULL;

    spin_lock_irqsave(&cls->lock, &irq_flags);
    if (!list_empty(&cls->devices)) {
        cur = device_get(CONTAINER_OF(cls->devices.next, device_t, class_node));
    }

    /* 双节点引用保活遍历（同 bus_for_each_device，防放锁窗口内 next 节点被并发摘除/释放） */
    while (cur != NULL) {
        list_head_t *next_pos = cur->class_node.next;
        device_t    *next_dev = (next_pos != &cls->devices)
                              ? device_get(CONTAINER_OF(next_pos, device_t, class_node))
                              : NULL;
        uint32       last_id  = cur->id;

        spin_unlock_irqrestore(&cls->lock, irq_flags);

        if (stale_put != NULL) {
            device_put(stale_put);
            stale_put = NULL;
        }

        ret = fn(cur, ctx);
        device_put(cur);

        if (ret != 0) {
            if (next_dev != NULL) {
                device_put(next_dev);
            }
            return ret;
        }

        spin_lock_irqsave(&cls->lock, &irq_flags);
        if (next_dev != NULL) {
            if (!list_empty(&next_dev->class_node)) {
                cur = next_dev;
            } else {
                stale_put = next_dev;
                cur       = class_find_next_by_id_locked(cls, last_id);
            }
        } else {
            cur = NULL;
        }
    }

    spin_unlock_irqrestore(&cls->lock, irq_flags);
    if (stale_put != NULL) {
        device_put(stale_put);
    }
    return 0;
}

/* =========================================================================
 * 7. 轻量级跨总线依赖边（DAG）：成环检测、建立、删除与自动回收
 * ========================================================================= */

/**
 * @brief 内部辅助（调用前必须已持有 g_dev_tree_lock）：判断从 start 能否沿下游到达 target
 *
 * 搜索范围同时覆盖“物理树子节点（children）”和“DAG 下游消费者（links_to_consumers）”。
 * 当准备添加新边 (supplier -> consumer) 时，调用 dev_dag_reaches_locked(consumer, supplier, 0)：
 * 若返回 TRUE，说明 consumer 已经是 supplier 的上游，加边必然成环，必须拒绝。
 */
static boolean dev_dag_reaches_locked(device_t *start, device_t *target, uint32 depth) {
    if (start == target) {
        return TRUE;
    }
    if (start == NULL || depth > DEVICE_TREE_MAX_DEPTH) {
        return FALSE;
    }

    DEV_LIST_FOR_EACH(pos, &start->children) {
        device_t *child = CONTAINER_OF(pos, device_t, sibling);
        if (dev_dag_reaches_locked(child, target, depth + 1U) == TRUE) {
            return TRUE;
        }
    }

    DEV_LIST_FOR_EACH(pos, &start->links_to_consumers) {
        device_link_t *link = CONTAINER_OF(pos, device_link_t, supplier_node);
        if (dev_dag_reaches_locked(link->consumer, target, depth + 1U) == TRUE) {
            return TRUE;
        }
    }

    return FALSE;
}

/**
 * @brief 创建一条跨总线有向依赖边：supplier -> consumer
 *
 * 语义：
 *   - S3 休眠时保证 consumer 先于 supplier 休眠；
 *   - S3 唤醒时保证 supplier 先于 consumer 唤醒。
 *
 * 并发与内存安全：
 *   先在锁外预分配 device_link_t，持 g_dev_tree_lock 完成查重与成环检测；
 *   若重复或成环则放锁后立即 kfree 释放，绝不在自旋锁临界区内调用分配/释放器。
 */
device_link_t *device_link_add(device_t *supplier, device_t *consumer, uint32 flags) {
    if (supplier == NULL || consumer == NULL || supplier == consumer) {
        PR_ERROR("[DEV] device_link_add invalid args (self-loop or NULL).\n");
        return NULL;
    }

    device_link_t *link = (device_link_t *)kzalloc(sizeof(device_link_t));
    if (link == NULL) {
        PR_ERROR("[DEV] device_link_add kzalloc failed.\n");
        return NULL;
    }

    uint64 irq_flags;
    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);

    /* 1. 查重：若已存在同向边，直接按位合并标志并复用旧边 */
    DEV_LIST_FOR_EACH(pos, &consumer->links_to_suppliers) {
        device_link_t *existing = CONTAINER_OF(pos, device_link_t, consumer_node);
        if (existing->supplier == supplier) {
            existing->flags |= flags;
            spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
            kfree(link);
            return existing;
        }
    }

    /* 2. 成环检测：严格维护“树 + 依赖边”的有向无环图（DAG）不变式 */
    if (dev_dag_reaches_locked(consumer, supplier, 0U) == TRUE) {
        spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
        kfree(link);
        PR_ERROR("[DEV] device_link_add rejected: cycle detected (%s -> %s).\n",
                 supplier->name, consumer->name);
        return NULL;
    }

    /* 3. 正式编织双端链表并持有双方原子引用计数，避免边指向悬空设备 */
    link->supplier = device_get(supplier);
    link->consumer = device_get(consumer);
    link->flags    = (flags == 0U) ? DL_FLAG_PM_ORDER : flags;

    list_head_init(&link->supplier_node);
    list_head_init(&link->consumer_node);
    list_add_tail(&link->supplier_node, &supplier->links_to_consumers);
    list_add_tail(&link->consumer_node, &consumer->links_to_suppliers);
    g_dag_link_count++;

    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);

    PR_INFO("[DEV] DAG link added: supplier '%s' -> consumer '%s'\n",
            supplier->name, consumer->name);
    return link;
}

/**
 * @brief 内部辅助（须持有 g_dev_tree_lock）：将单条边从两端设备的依赖链表摘除
 */
static void device_link_unlink_locked(device_link_t *link) {
    list_del(&link->supplier_node);
    list_del(&link->consumer_node);
    list_head_init(&link->supplier_node);
    list_head_init(&link->consumer_node);
    if (g_dag_link_count > 0U) {
        g_dag_link_count--;
    }
}

/**
 * @brief 显式删除一条跨总线依赖边并释放其内存与双方引用计数
 */
void device_link_del(device_link_t *link) {
    if (link == NULL) {
        return;
    }

    uint64    irq_flags;
    device_t *sup = NULL;
    device_t *con = NULL;

    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);
    sup = link->supplier;
    con = link->consumer;
    link->supplier = NULL;
    link->consumer = NULL;
    device_link_unlink_locked(link);
    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);

    /* 在锁外归还引用并释放内存，防止 release 回调在锁内重入 */
    device_put(sup);
    device_put(con);
    kfree(link);
}

/**
 * @brief 设备注销时自动清理与该设备相连的全部入边（suppliers）与出边（consumers）
 */
static void device_links_cleanup_for(device_t *dev) {
    for (;;) {
        device_link_t *victim = NULL;
        device_t      *sup    = NULL;
        device_t      *con    = NULL;
        uint64         irq_flags;

        spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);
        if (!list_empty(&dev->links_to_suppliers)) {
            victim = CONTAINER_OF(dev->links_to_suppliers.next, device_link_t, consumer_node);
        } else if (!list_empty(&dev->links_to_consumers)) {
            victim = CONTAINER_OF(dev->links_to_consumers.next, device_link_t, supplier_node);
        }

        if (victim != NULL) {
            sup = victim->supplier;
            con = victim->consumer;
            victim->supplier = NULL;
            victim->consumer = NULL;
            device_link_unlink_locked(victim);
        }
        spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);

        if (victim == NULL) {
            break;
        }
        device_put(sup);
        device_put(con);
        kfree(victim);
    }
}

/* =========================================================================
 * 8. 内部核心撮合引擎：单设备绑定驱动与解绑驱动
 * ========================================================================= */

/**
 * @brief 尝试将驱动 drv 绑定到设备 dev（调用方绝对不可持有任何全局锁或总线锁）
 *
 * 执行流程：
 *   1. 持单设备锁原子占位（dev->driver = drv），阻止并发双绑；
 *   2. 释放锁后调用总线 probe 包装钩子或 drv->probe(dev)；
 *   3. 成功则置态 DEV_STATE_BOUND，失败则清零 dev->driver 回滚至 DEV_STATE_REGISTERED。
 */
/**
 * @brief 内部辅助（须持有 g_dev_tree_lock）：将设备从全局延迟探测队列摘除
 */
static void device_deferred_probe_remove_locked(device_t *dev) {
    if (dev != NULL && !list_empty(&dev->deferred_node)) {
        list_del(&dev->deferred_node);
        list_head_init(&dev->deferred_node);
    }
}

/**
 * @brief 将返回 DEV_ERR_PROBE_DEFER 的设备挂入全局延迟探测队列（防重复入队）
 */
static void device_deferred_probe_add(device_t *dev) {
    if (dev == NULL) {
        return;
    }
    uint64 irq_flags;
    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);
    if (dev->state == DEV_STATE_REGISTERED && list_empty(&dev->deferred_node)) {
        list_add_tail(&dev->deferred_node, &g_deferred_probe_list);
    }
    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
}

/**
 * @brief 固定点迭代重试全局延迟探测队列（防重入、零递归、必定终止）
 *
 * 原理：
 *   每当任意新设备 probe 成功，可能解锁了延迟队列中某些下游设备的上游依赖（如 IOAPIC / IOMMU）。
 *   本函数将当前 g_deferred_probe_list 整体摘出到局部栈链表 retry_list 逐个重探；
 *   若本轮至少有 1 个设备新绑定成功且队列非空，则自动推进下一轮，直至无新进展为止。
 */
void device_trigger_deferred_probes(void) {
    if (g_device_core_inited == FALSE) {
        return;
    }

    uint64 irq_flags;
    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);
    if (g_defer_running == TRUE) {
        /* 已有外层正在跑延迟队列：只需置进展标志，由外层固定点循环顺带复扫 */
        g_defer_progressed = TRUE;
        spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
        return;
    }
    if (list_empty(&g_deferred_probe_list)) {
        spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
        return;
    }
    g_defer_running = TRUE;

    for (;;) {
        list_head_t retry_list;
        list_head_init(&retry_list);
        g_defer_progressed = FALSE;

        /* 将当前待重试设备转移到局部链表，并统一 device_get() 保活 */
        while (!list_empty(&g_deferred_probe_list)) {
            list_head_t *node = g_deferred_probe_list.next;
            device_t    *dev  = CONTAINER_OF(node, device_t, deferred_node);
            list_del(node);
            list_add_tail(node, &retry_list);
            device_get(dev);
        }
        spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);

        /* 锁外逐个重新撮合绑定（若仍缺依赖会再次被放回 g_deferred_probe_list） */
        while (!list_empty(&retry_list)) {
            list_head_t *node = retry_list.next;
            device_t    *dev  = CONTAINER_OF(node, device_t, deferred_node);
            list_del(node);
            list_head_init(node);

            if (dev->state == DEV_STATE_REGISTERED && dev->driver == NULL) {
                device_try_attach_driver(dev);
            }
            device_put(dev);
        }

        spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);
        if (g_defer_progressed == FALSE || list_empty(&g_deferred_probe_list)) {
            break;
        }
    }

    g_defer_running = FALSE;
    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
}

static int32 device_bind_driver(device_t *dev, driver_t *drv) {
    if (dev == NULL || drv == NULL || dev->bus == NULL) {
        return -1;
    }

    uint64 irq_flags;
    spin_lock_irqsave(&dev->lock, &irq_flags);
    if (dev->state != DEV_STATE_REGISTERED || dev->driver != NULL) {
        spin_unlock_irqrestore(&dev->lock, irq_flags);
        return -1;
    }
    dev->driver = drv;
    spin_unlock_irqrestore(&dev->lock, irq_flags);

    int32 ret = 0;
    if (dev->bus->probe != NULL) {
        ret = dev->bus->probe(dev);
    } else if (drv->probe != NULL) {
        ret = drv->probe(dev);
    }

    if (ret == 0) {
        uint64 dev_flags;
        spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);
        device_deferred_probe_remove_locked(dev);
        g_defer_progressed = TRUE;
        spin_lock_irqsave(&dev->lock, &dev_flags); /* 严格遵循 g_dev_tree_lock > dev->lock */
        dev->state = DEV_STATE_BOUND;
        spin_unlock_irqrestore(&dev->lock, dev_flags);
        spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);

        PR_INFO("[DEV] Bound '%s' (id=%d) <-> driver '%s' on bus '%s'\n",
                dev->name, (int32)dev->id, drv->name, dev->bus->name);

        /* 新设备就绪，自动唤醒等待上游依赖的延迟探测设备 */
        device_trigger_deferred_probes();
        return 0;
    } else {
        /* 对齐 Linux drivers/base/dd.c：probe 失败自动清空 driver_data，防止残留悬空指针 */
        spin_lock_irqsave(&dev->lock, &irq_flags);
        dev->driver      = NULL;
        dev->driver_data = NULL;
        dev->state       = DEV_STATE_REGISTERED;
        spin_unlock_irqrestore(&dev->lock, irq_flags);

        if (ret == DEV_ERR_PROBE_DEFER) {
            device_deferred_probe_add(dev);
            PR_INFO("[DEV] Driver '%s' deferred probe for '%s' (waiting for supplier)\n",
                    drv->name, dev->name);
        } else {
            PR_WARN("[DEV] Driver '%s' failed to probe '%s' (ret=%d)\n",
                    drv->name, dev->name, ret);
        }
        return ret;
    }
}

/**
 * @brief 解绑指定设备当前绑定的驱动（先自动摘除功能类，再在无锁上下文中调用 remove）
 */
static void device_unbind_driver(device_t *dev) {
    if (dev == NULL) {
        return;
    }

    uint64    irq_flags;
    driver_t *drv = NULL;

    spin_lock_irqsave(&dev->lock, &irq_flags);
    if (dev->driver == NULL) {
        spin_unlock_irqrestore(&dev->lock, irq_flags);
        return;
    }
    drv = dev->driver;
    spin_unlock_irqrestore(&dev->lock, irq_flags);

    /* 先将设备从功能类摘除，确保上层子系统不再向即将移除的驱动发请求 */
    device_detach_class(dev);

    if (dev->bus != NULL && dev->bus->remove != NULL) {
        dev->bus->remove(dev);
    } else if (drv->remove != NULL) {
        drv->remove(dev);
    }

    spin_lock_irqsave(&dev->lock, &irq_flags);
    /* 对齐 Linux drivers/base/dd.c：驱动解绑后核心层统一兜底清零 driver_data */
    dev->driver      = NULL;
    dev->driver_data = NULL;
    if (dev->state != DEV_STATE_REMOVING) {
        dev->state = DEV_STATE_REGISTERED;
    }
    spin_unlock_irqrestore(&dev->lock, irq_flags);

    PR_INFO("[DEV] Unbound '%s' (id=%d) from driver '%s'\n",
            dev->name, (int32)dev->id, drv->name);
}

/**
 * @brief 为刚注册的设备在所属总线上顺序搜索首个匹配驱动并尝试绑定
 */
static void device_try_attach_driver(device_t *dev) {
    if (dev == NULL || dev->bus == NULL || dev->bus->match == NULL) {
        return;
    }

    bus_t  *bus = dev->bus;
    uint64  irq_flags;

    spin_lock_irqsave(&bus->lock, &irq_flags);
    list_head_t *pos = bus->drivers.next;

    while (pos != &bus->drivers) {
        driver_t    *drv      = CONTAINER_OF(pos, driver_t, bus_node);
        list_head_t *next_pos = pos->next;
        driver_t    *next_drv = (next_pos != &bus->drivers)
                              ? CONTAINER_OF(next_pos, driver_t, bus_node)
                              : NULL;

        /* 放锁后再执行总线 match 与驱动 probe，允许 probe 内部嵌套注册子设备 */
        spin_unlock_irqrestore(&bus->lock, irq_flags);

        if (bus->match(dev, drv) == TRUE) {
            int32 ret = device_bind_driver(dev, drv);
            if (ret == 0 || ret == DEV_ERR_PROBE_DEFER) {
                /* 绑定成功或已明确进入延迟探测队列，无需继续尝试其他驱动 */
                return;
            }
        }

        spin_lock_irqsave(&bus->lock, &irq_flags);
        if (next_drv == NULL) {
            break;
        }
        /* 若 next_drv 在放锁窗口内被并发 driver_unregister 摘除，安全结束本轮避免踩悬空链表 */
        if (list_empty(&next_drv->bus_node)) {
            break;
        }
        pos = &next_drv->bus_node;
    }

    spin_unlock_irqrestore(&bus->lock, irq_flags);
}

/* =========================================================================
 * 9. 设备与驱动的注册 / 级联注销公开接口
 * ========================================================================= */

/**
 * @brief 初始化 device_t 全部基础字段（注册前调用）
 *
 * @param dev    目标设备基类指针
 * @param name   设备实例名（截断安全拷贝至 DEVICE_NAME_MAX）
 * @param parent 父设备指针（传 NULL 表示挂载至全局虚拟根 root）
 * @param bus    归属总线指针（可为 NULL）
 */
void device_init_struct(device_t *dev, const char8 *name, device_t *parent, bus_t *bus) {
    if (dev == NULL) {
        return;
    }

    dev_str_copy(dev->name, name, DEVICE_NAME_MAX);
    dev->id           = 0U;
    dev->state        = DEV_STATE_UNREGISTERED;
    dev->pm_mark      = 0U;
    dev->lock         = 0U;
    dev->ref_count    = 1U;
    dev->parent       = parent;
    dev->bus          = bus;
    dev->driver       = NULL;
    dev->dev_class    = NULL;
    dev->numa_node    = DEV_NUMA_NONE;
    dev->iommu_domain = NULL;
    dev->driver_data  = NULL;
    dev->release      = NULL;

    list_head_init(&dev->children);
    list_head_init(&dev->sibling);
    list_head_init(&dev->bus_node);
    list_head_init(&dev->class_node);
    list_head_init(&dev->links_to_suppliers);
    list_head_init(&dev->links_to_consumers);
    list_head_init(&dev->all_node);
    list_head_init(&dev->deferred_node);
}

/**
 * @brief 注册设备至纵向拓扑树、全局注册序链表与横向总线链表，并自动尝试绑定驱动
 */
int32 device_register(device_t *dev) {
    if (dev == NULL || dev->name[0] == '\0') {
        PR_ERROR("[DEV] device_register failed: invalid device or empty name.\n");
        return -1;
    }
    if (g_device_core_inited == FALSE) {
        device_core_setup();
    }

    device_t *parent = (dev->parent != NULL) ? dev->parent : &g_root_device;
    uint64    irq_flags;

    /* 1. 挂入纵向物理树（parent->children）与全局拓扑序链表（g_device_all_list） */
    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);

    if (dev->state != DEV_STATE_UNREGISTERED) {
        spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
        PR_WARN("[DEV] device_register ignored: '%s' already registered.\n", dev->name);
        return -1;
    }
    if (parent != &g_root_device &&
        (parent->state == DEV_STATE_UNREGISTERED || parent->state == DEV_STATE_REMOVING)) {
        spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
        PR_ERROR("[DEV] device_register failed: parent '%s' inactive.\n", parent->name);
        return -1;
    }

    dev->id     = g_next_device_id++;
    dev->parent = parent;
    dev->state  = DEV_STATE_REGISTERED;

    /* 子设备存活期间持有父节点引用，防止父桥在子设备卸载前被提前释放 */
    if (parent != &g_root_device) {
        device_get(parent);
    }

    list_add_tail(&dev->sibling, &parent->children);
    /* 尾插全局序链表：父节点必然早已入链，因此天然维持“父先于子”顺序 */
    list_add_tail(&dev->all_node, &g_device_all_list);

    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);

    /* 2. 挂入所属总线的横向设备链表 */
    if (dev->bus != NULL) {
        spin_lock_irqsave(&dev->bus->lock, &irq_flags);
        list_add_tail(&dev->bus_node, &dev->bus->devices);
        dev->bus->dev_count++;
        spin_unlock_irqrestore(&dev->bus->lock, irq_flags);
    }

    /* 3. 全部全局锁释放完毕后，尝试与总线上已有驱动自动撮合绑定 */
    device_try_attach_driver(dev);
    return 0;
}

/**
 * @brief 注销设备（安全级联卸载全部子设备、清理 DAG 边、解绑驱动并释放初始引用）
 */
void device_unregister(device_t *dev) {
    if (dev == NULL || dev == &g_root_device) {
        return;
    }

    uint64 irq_flags;
    uint64 dev_flags;

    /*
     * 1. 按全局锁序（g_dev_tree_lock > dev->lock）原子置态 REMOVING 并移出延迟探测队列：
     *    与 device_register() 中检查 parent->state 共享同一把 g_dev_tree_lock，
     *    彻底杜绝“父刚进入 REMOVING、子同时绕过检查挂入 children”的 SMP 竞态。
     */
    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);
    spin_lock_irqsave(&dev->lock, &dev_flags);
    if (dev->state == DEV_STATE_UNREGISTERED || dev->state == DEV_STATE_REMOVING) {
        spin_unlock_irqrestore(&dev->lock, dev_flags);
        spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
        return;
    }
    dev->state = DEV_STATE_REMOVING;
    spin_unlock_irqrestore(&dev->lock, dev_flags);
    device_deferred_probe_remove_locked(dev);
    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);

    /* 2. 级联卸载全部子设备（每次在树锁内取首子节点并加引用，放锁后递归注销） */
    for (;;) {
        device_t *child = NULL;

        spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);
        if (!list_empty(&dev->children)) {
            child = CONTAINER_OF(dev->children.next, device_t, sibling);
            device_get(child);
        }
        spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);

        if (child == NULL) {
            break;
        }
        device_unregister(child);
        device_put(child);
    }

    /* 3. 自动清理与本设备关联的所有 DAG 上下游依赖边 */
    device_links_cleanup_for(dev);

    /* 4. 解绑当前驱动（内部自动先摘除功能设备类，再调用 drv->remove） */
    device_unbind_driver(dev);

    /* 5. 从所属总线横向设备链表摘除 */
    if (dev->bus != NULL) {
        spin_lock_irqsave(&dev->bus->lock, &irq_flags);
        list_del(&dev->bus_node);
        list_head_init(&dev->bus_node);
        if (dev->bus->dev_count > 0U) {
            dev->bus->dev_count--;
        }
        spin_unlock_irqrestore(&dev->bus->lock, irq_flags);
    }

    /* 6. 从纵向拓扑树（parent->children）与全局序链表（g_device_all_list）摘除 */
    device_t *parent = NULL;
    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);
    parent = dev->parent;
    list_del(&dev->sibling);
    list_head_init(&dev->sibling);
    list_del(&dev->all_node);
    list_head_init(&dev->all_node);
    dev->parent = NULL;
    dev->state  = DEV_STATE_UNREGISTERED;
    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);

    /* 7. 归还父节点引用，并释放本设备注册时的初始引用（归零时触发 dev->release） */
    if (parent != NULL && parent != &g_root_device) {
        device_put(parent);
    }
    device_put(dev);
}

/**
 * @brief 注册驱动至所属总线，并自动反向扫描认领总线上所有未绑定的匹配设备
 */
int32 driver_register(driver_t *drv) {
    if (drv == NULL || drv->name == NULL || drv->bus == NULL) {
        PR_ERROR("[DEV] driver_register failed: invalid driver or null bus.\n");
        return -1;
    }

    bus_t  *bus = drv->bus;
    uint64  irq_flags;

    /* 1. 驱动入链 bus->drivers */
    spin_lock_irqsave(&bus->lock, &irq_flags);
    list_head_init(&drv->bus_node);
    list_add_tail(&drv->bus_node, &bus->drivers);
    bus->drv_count++;

    /* 2. 双节点引用保活扫描该总线上所有未绑定设备，放锁后尝试 match + bind */
    device_t *cur       = (!list_empty(&bus->devices))
                        ? device_get(CONTAINER_OF(bus->devices.next, device_t, bus_node))
                        : NULL;
    device_t *stale_put = NULL;

    while (cur != NULL) {
        list_head_t *next_pos = cur->bus_node.next;
        device_t    *next_dev = (next_pos != &bus->devices)
                              ? device_get(CONTAINER_OF(next_pos, device_t, bus_node))
                              : NULL;
        uint32       last_id  = cur->id;
        boolean      need_try = (cur->state == DEV_STATE_REGISTERED && cur->driver == NULL)
                              ? TRUE : FALSE;

        spin_unlock_irqrestore(&bus->lock, irq_flags);

        if (stale_put != NULL) {
            device_put(stale_put);
            stale_put = NULL;
        }

        if (need_try == TRUE) {
            if (bus->match != NULL && bus->match(cur, drv) == TRUE) {
                (void)device_bind_driver(cur, drv);
            }
        }
        device_put(cur);

        spin_lock_irqsave(&bus->lock, &irq_flags);
        if (next_dev != NULL) {
            if (!list_empty(&next_dev->bus_node)) {
                cur = next_dev;
            } else {
                stale_put = next_dev;
                cur       = bus_find_next_by_id_locked(bus, last_id);
            }
        } else {
            cur = NULL;
        }
    }

    spin_unlock_irqrestore(&bus->lock, irq_flags);
    if (stale_put != NULL) {
        device_put(stale_put);
    }
    PR_INFO("[DEV] Driver '%s' registered on bus '%s'.\n", drv->name, bus->name);
    return 0;
}

/**
 * @brief 注销驱动：先从总线驱动链表摘除，再逐一解绑该驱动名下全部设备
 */
void driver_unregister(driver_t *drv) {
    if (drv == NULL || drv->bus == NULL) {
        return;
    }

    bus_t  *bus = drv->bus;
    uint64  irq_flags;

    spin_lock_irqsave(&bus->lock, &irq_flags);
    list_del(&drv->bus_node);
    list_head_init(&drv->bus_node);
    if (bus->drv_count > 0U) {
        bus->drv_count--;
    }

    /* 双节点引用保活扫描该总线设备，逐一解绑归属本驱动的设备 */
    device_t *cur       = (!list_empty(&bus->devices))
                        ? device_get(CONTAINER_OF(bus->devices.next, device_t, bus_node))
                        : NULL;
    device_t *stale_put = NULL;

    while (cur != NULL) {
        list_head_t *next_pos = cur->bus_node.next;
        device_t    *next_dev = (next_pos != &bus->devices)
                              ? device_get(CONTAINER_OF(next_pos, device_t, bus_node))
                              : NULL;
        uint32       last_id  = cur->id;
        boolean      matched  = (cur->driver == drv) ? TRUE : FALSE;

        spin_unlock_irqrestore(&bus->lock, irq_flags);

        if (stale_put != NULL) {
            device_put(stale_put);
            stale_put = NULL;
        }

        if (matched == TRUE) {
            device_unbind_driver(cur);
        }
        device_put(cur);

        spin_lock_irqsave(&bus->lock, &irq_flags);
        if (next_dev != NULL) {
            if (!list_empty(&next_dev->bus_node)) {
                cur = next_dev;
            } else {
                stale_put = next_dev;
                cur       = bus_find_next_by_id_locked(bus, last_id);
            }
        } else {
            cur = NULL;
        }
    }

    spin_unlock_irqrestore(&bus->lock, irq_flags);
    if (stale_put != NULL) {
        device_put(stale_put);
    }
    PR_INFO("[DEV] Driver '%s' unregistered from bus '%s'.\n", drv->name, bus->name);
}

/* =========================================================================
 * 10. 全局电源管理与关机（零动态分配，自适应线性快路径与 DAG 拓扑排序）
 * ========================================================================= */

/** 清除所有设备的内部三色拓扑排序标记（0=未访问, 1=访问中, 2=已完成） */
static void device_pm_clear_marks(void) {
    DEV_LIST_FOR_EACH(pos, &g_device_all_list) {
        device_t *dev = CONTAINER_OF(pos, device_t, all_node);
        dev->pm_mark = 0U;
    }
}

/**
 * @brief 单设备 suspend 分发（总线级包装钩子优先于驱动级回调，支持 PCIe D3hot 等总线电源管理）
 */
static int32 device_invoke_suspend(device_t *dev) {
    if (dev->bus != NULL && dev->bus->suspend != NULL) {
        return dev->bus->suspend(dev);
    }
    if (dev->driver != NULL && dev->driver->suspend != NULL) {
        return dev->driver->suspend(dev);
    }
    return 0;
}

/**
 * @brief 单设备 resume 分发（总线级包装钩子优先于驱动级回调，支持 PCIe D0 恢复与 BAR 回刷）
 */
static int32 device_invoke_resume(device_t *dev) {
    if (dev->bus != NULL && dev->bus->resume != NULL) {
        return dev->bus->resume(dev);
    }
    if (dev->driver != NULL && dev->driver->resume != NULL) {
        return dev->driver->resume(dev);
    }
    return 0;
}

/**
 * @brief 单设备 shutdown 分发（总线级包装钩子优先于驱动级回调）
 */
static void device_invoke_shutdown(device_t *dev) {
    if (dev->bus != NULL && dev->bus->shutdown != NULL) {
        dev->bus->shutdown(dev);
    } else if (dev->driver != NULL && dev->driver->shutdown != NULL) {
        dev->driver->shutdown(dev);
    }
}

/**
 * @brief 后序 DFS 休眠：先确保本节点全部子设备与 DAG 下游消费者进入休眠，再休眠本节点
 */
static int32 device_suspend_dfs(device_t *dev) {
    if (dev == NULL || dev == &g_root_device || dev->pm_mark == 2U) {
        return 0;
    }
    if (dev->pm_mark == 1U) {
        return 0; /* 防御性跳环 */
    }
    dev->pm_mark = 1U;

    /* 1. 先休眠纵向树上的全部子节点 */
    DEV_LIST_FOR_EACH(pos, &dev->children) {
        device_t *child = CONTAINER_OF(pos, device_t, sibling);
        int32 ret = device_suspend_dfs(child);
        if (ret != 0) {
            return ret;
        }
    }

    /* 2. 再休眠跨总线 DAG 下游消费者（带 DL_FLAG_PM_ORDER 标志） */
    DEV_LIST_FOR_EACH(pos, &dev->links_to_consumers) {
        device_link_t *link = CONTAINER_OF(pos, device_link_t, supplier_node);
        if ((link->flags & DL_FLAG_PM_ORDER) != 0U) {
            int32 ret = device_suspend_dfs(link->consumer);
            if (ret != 0) {
                return ret;
            }
        }
    }

    /* 3. 最后执行本设备自身的总线或驱动 suspend 回调 */
    if (dev->state == DEV_STATE_BOUND && dev->driver != NULL) {
        int32 err = device_invoke_suspend(dev);
        if (err != 0) {
            PR_ERROR("[DEV] Suspend aborted by '%s' (err=%d)\n", dev->name, err);
            return err;
        }
        dev->state = DEV_STATE_SUSPENDED;
    }

    dev->pm_mark = 2U;
    return 0;
}

/**
 * @brief 前置依赖 DFS 唤醒：先确保父节点与 DAG 上游供应者全部唤醒，再唤醒本节点
 */
static void device_resume_dfs(device_t *dev) {
    if (dev == NULL || dev == &g_root_device || dev->pm_mark == 2U) {
        return;
    }
    if (dev->pm_mark == 1U) {
        return;
    }
    dev->pm_mark = 1U;

    /* 1. 先唤醒纵向树上的父节点 */
    if (dev->parent != NULL && dev->parent != &g_root_device) {
        device_resume_dfs(dev->parent);
    }

    /* 2. 再唤醒跨总线 DAG 上游供应者（例如 IOAPIC / IOMMU） */
    DEV_LIST_FOR_EACH(pos, &dev->links_to_suppliers) {
        device_link_t *link = CONTAINER_OF(pos, device_link_t, consumer_node);
        if ((link->flags & DL_FLAG_PM_ORDER) != 0U) {
            device_resume_dfs(link->supplier);
        }
    }

    /* 3. 最后唤醒本设备自身的总线或驱动 resume 回调 */
    if (dev->state == DEV_STATE_SUSPENDED && dev->driver != NULL) {
        int32 ret = device_invoke_resume(dev);
        if (ret != 0) {
            PR_ERROR("[DEV] Resume failed on '%s' (ret=%d)\n", dev->name, ret);
        }
        dev->state = DEV_STATE_BOUND;
    }

    dev->pm_mark = 2U;
}

/**
 * @brief 后序 DFS 关机静默：先静默全部子设备与 DAG 下游消费者（如 NVMe），再静默供应者（如 IOMMU/IOAPIC）
 */
static void device_shutdown_dfs(device_t *dev) {
    if (dev == NULL || dev == &g_root_device || dev->pm_mark == 2U) {
        return;
    }
    if (dev->pm_mark == 1U) {
        return;
    }
    dev->pm_mark = 1U;

    DEV_LIST_FOR_EACH(pos, &dev->children) {
        device_t *child = CONTAINER_OF(pos, device_t, sibling);
        device_shutdown_dfs(child);
    }

    DEV_LIST_FOR_EACH(pos, &dev->links_to_consumers) {
        device_link_t *link = CONTAINER_OF(pos, device_link_t, supplier_node);
        if ((link->flags & DL_FLAG_PM_ORDER) != 0U) {
            device_shutdown_dfs(link->consumer);
        }
    }

    device_invoke_shutdown(dev);
    dev->pm_mark = 2U;
}

/**
 * @brief S3 深度休眠总入口（任一设备拒绝休眠时自动按正序回滚唤醒已休眠设备）
 */
int32 device_suspend_all(void) {
    if (g_device_core_inited == FALSE) {
        return 0;
    }

    int32 err = 0;

    if (g_dag_link_count == 0U) {
        /* 快路径：无跨总线 DAG 边时，逆序扫描 g_device_all_list 即为严格子先于父 */
        DEV_LIST_FOR_EACH_PREV_SAFE(pos, tmp, &g_device_all_list) {
            device_t *dev = CONTAINER_OF(pos, device_t, all_node);
            if (dev->state != DEV_STATE_BOUND || dev->driver == NULL) {
                continue;
            }
            err = device_invoke_suspend(dev);
            if (err != 0) {
                PR_ERROR("[DEV] Suspend aborted by '%s' (err=%d), rolling back...\n",
                         dev->name, err);
                break;
            }
            dev->state = DEV_STATE_SUSPENDED;
        }
    } else {
        /* 存在跨总线 DAG 边：自动切换 DFS 拓扑保序 */
        device_pm_clear_marks();
        DEV_LIST_FOR_EACH_PREV_SAFE(pos, tmp, &g_device_all_list) {
            device_t *dev = CONTAINER_OF(pos, device_t, all_node);
            err = device_suspend_dfs(dev);
            if (err != 0) {
                break;
            }
        }
    }

    /* 失败回滚：按拓扑正序唤醒已置为 DEV_STATE_SUSPENDED 的设备 */
    if (err != 0) {
        device_resume_all();
        return err;
    }

    PR_INFO("[DEV] All devices suspended successfully.\n");
    return 0;
}

/**
 * @brief S3 唤醒恢复总入口（严格保证父节点与 DAG 上游供应者先于子设备/消费者恢复）
 */
void device_resume_all(void) {
    if (g_device_core_inited == FALSE) {
        return;
    }

    if (g_dag_link_count == 0U) {
        DEV_LIST_FOR_EACH_SAFE(pos, tmp, &g_device_all_list) {
            device_t *dev = CONTAINER_OF(pos, device_t, all_node);
            if (dev->state != DEV_STATE_SUSPENDED || dev->driver == NULL) {
                continue;
            }
            int32 ret = device_invoke_resume(dev);
            if (ret != 0) {
                PR_ERROR("[DEV] Resume failed on '%s' (ret=%d)\n", dev->name, ret);
            }
            dev->state = DEV_STATE_BOUND;
        }
    } else {
        device_pm_clear_marks();
        DEV_LIST_FOR_EACH_SAFE(pos, tmp, &g_device_all_list) {
            device_t *dev = CONTAINER_OF(pos, device_t, all_node);
            device_resume_dfs(dev);
        }
    }

    PR_INFO("[DEV] All devices resumed.\n");
}

/**
 * @brief 系统关机/重启前静默所有硬件（与 S3 休眠一致，同时保证树父子逆序与 DAG 依赖逆序）
 */
void device_shutdown_all(void) {
    if (g_device_core_inited == FALSE) {
        return;
    }

    if (g_dag_link_count == 0U) {
        DEV_LIST_FOR_EACH_PREV_SAFE(pos, tmp, &g_device_all_list) {
            device_t *dev = CONTAINER_OF(pos, device_t, all_node);
            device_invoke_shutdown(dev);
        }
    } else {
        device_pm_clear_marks();
        DEV_LIST_FOR_EACH_PREV_SAFE(pos, tmp, &g_device_all_list) {
            device_t *dev = CONTAINER_OF(pos, device_t, all_node);
            device_shutdown_dfs(dev);
        }
    }

    PR_INFO("[DEV] All devices shut down.\n");
}

/* =========================================================================
 * 11. 调试自省：打印全局设备拓扑树、DAG 依赖、总线总览与功能类总览
 * ========================================================================= */

/**
 * @brief 内部递归打印单个设备节点及其下游子树
 */
static void device_dump_node_recursive(const device_t *dev, uint32 depth) {
    if (dev == NULL || depth > DEVICE_TREE_MAX_DEPTH) {
        return;
    }

    for (uint32 i = 0U; i < depth; i++) {
        PR_INFO("  ");
    }

    const char *bus_name = (dev->bus != NULL) ? dev->bus->name : "none";
    const char *drv_name = (dev->driver != NULL) ? dev->driver->name : "unbound";
    const char *cls_name = (dev->dev_class != NULL) ? dev->dev_class->name : "none";

    PR_INFO("- [%d] %s (bus=%s, drv=%s, class=%s, numa=%d, ref=%d)\n",
            (int32)dev->id,
            dev->name,
            bus_name,
            drv_name,
            cls_name,
            dev->numa_node,
            (int32)dev->ref_count);

    /* 若该设备存在跨总线 DAG 上游依赖，缩进附注打印 */
    DEV_LIST_FOR_EACH(lpos, &dev->links_to_suppliers) {
        const device_link_t *link = CONTAINER_OF(lpos, device_link_t, consumer_node);
        for (uint32 i = 0U; i <= depth; i++) {
            PR_INFO("  ");
        }
        PR_INFO("  -> depends on '%s'\n", link->supplier->name);
    }

    DEV_LIST_FOR_EACH(pos, &dev->children) {
        const device_t *child = CONTAINER_OF(pos, device_t, sibling);
        device_dump_node_recursive(child, depth + 1U);
    }
}

void device_dump_tree(void) {
    if (g_device_core_inited == FALSE) {
        return;
    }

    /* 持 g_dev_tree_lock 保护多核 Shell 随时调用打印时不被并发热拔出破坏链表 */
    uint64 irq_flags;
    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);
    PR_INFO("========== Global Device Topology Tree ==========\n");
    device_dump_node_recursive(&g_root_device, 0U);
    PR_INFO("=================================================\n");
    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
}

void bus_dump_all(void) {
    if (g_device_core_inited == FALSE) {
        return;
    }

    uint64 irq_flags;
    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);
    PR_INFO("========== Registered Buses ==========\n");
    DEV_LIST_FOR_EACH(pos, &g_bus_list) {
        const bus_t *bus = CONTAINER_OF(pos, bus_t, bus_node);
        PR_INFO("  bus '%s': devices=%d, drivers=%d\n",
                bus->name, (int32)bus->dev_count, (int32)bus->drv_count);
    }
    PR_INFO("======================================\n");
    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
}

void device_class_dump_all(void) {
    if (g_device_core_inited == FALSE) {
        return;
    }

    uint64 irq_flags;
    spin_lock_irqsave(&g_dev_tree_lock, &irq_flags);
    PR_INFO("========== Registered Device Classes ==========\n");
    DEV_LIST_FOR_EACH(pos, &g_class_list) {
        const device_class_t *cls = CONTAINER_OF(pos, device_class_t, class_node);
        PR_INFO("  class '%s': devices=%d\n", cls->name, (int32)cls->dev_count);
    }
    PR_INFO("===============================================\n");
    spin_unlock_irqrestore(&g_dev_tree_lock, irq_flags);
}