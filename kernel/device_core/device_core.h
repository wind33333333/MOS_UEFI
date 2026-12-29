#pragma once
#include "../include/moslib.h"
#include "../include/list.h"

/**
 * @file device_core.h
 * @brief MOS_UEFI 全局设备树、总线、驱动、功能类与轻量级 DAG 依赖图核心头文件
 *
 * 架构设计总览（零拷贝四视图）：
 *   系统中每一个物理或虚拟硬件控制器在堆中仅分配一次外层结构体内存（如 ioapic_device_t、
 *   hpet_device_t、pcie_device_t），其内部嵌入的通用基类 device_t 同时被织入四套正交视图：
 *     1. 纵向物理拓扑树（parent / children / sibling）
 *        - 跨总线表达真实的物理供电、复位与总线桥接层级（例如 root -> pci_host0 -> xhci0 -> usb_kbd0）；
 *        - 负责热拔出时的级联子树卸载，以及父子节点间的引用计数保活。
 *     2. 横向总线链表（bus->devices / bus->drivers via bus_node）
 *        - 按连接协议隔离（platform_bus / pcie_bus / usb_bus / acpi_bus / cpu_bus）；
 *        - 每条总线独立定义 match(dev, drv) 匹配规则，实现“设备先到”与“驱动先到”的双向自动撮合。
 *     3. 横向跨总线功能设备类（dev_class->devices via class_node）
 *        - 对应 Linux /sys/class/ 思想，屏蔽底层总线差异，按对外功能聚合设备
 *          （如 irqchip / clock / block / net / input）。
 *     4. 轻量级跨总线依赖图（DAG：links_to_suppliers / links_to_consumers）
 *        - 解决“两设备在树上无父子关系、但 S3 休眠/唤醒存在严格先后顺序”的现代硬件难题
 *          （如 PCIe NVMe 依赖 Platform IOMMU，非 FSB HPET 依赖 IOAPIC）；
 *        - 创建边时强制执行成环检测，严格维护有向无环图（DAG）不变式。
 *
 * 并发与锁序红线：
 *   - 全局锁 g_dev_tree_lock > 总线锁 bus->lock > 功能类锁 cls->lock > 单设备锁 dev->lock；
 *   - 严禁在持有任何全局锁或总线锁期间回调 drv->probe() / remove() / suspend() / resume()，
 *     因为桥接设备（如 PCIe 主桥、xHCI）在 probe 中必然嵌套调用 device_register() 注册子设备。
 */

/* =========================================================================
 * 1. 全局常量与通用侵入式链表遍历宏
 *
 * 依赖 ../../include/moslib.h 提供的标准双向链表与并发原语：
 *   - list_head_t / list_head_init / list_add / list_add_tail / list_del / list_empty
 *   - CONTAINER_OF(ptr, type, member)
 *   - spin_lock_irqsave / spin_unlock_irqrestore
 * ========================================================================= */

/** 设备实例名称最大字节数（含结尾 '\0' 终止符） */
#define DEVICE_NAME_MAX         32U

/** 表示该设备不亲和任何特定 NUMA 节点（或系统未启用 NUMA） */
#define DEV_NUMA_NONE           (-1)

/** 递归打印设备树与 DAG 成环检测的最大深度防线（防止畸形拓扑耗尽内核栈） */
#define DEVICE_TREE_MAX_DEPTH   16U

/**
 * @brief 正向只读遍历双向链表
 * @note  循环体内部绝对禁止删除 pos 节点；如需删除请改用 DEV_LIST_FOR_EACH_SAFE。
 */
#define DEV_LIST_FOR_EACH(pos, head) \
    for (list_head_t *(pos) = (head)->next; (pos) != (head); (pos) = (pos)->next)

/**
 * @brief 正向安全遍历双向链表（提前暂存后继节点 tmp，允许在循环内安全摘除 pos）
 */
#define DEV_LIST_FOR_EACH_SAFE(pos, tmp, head) \
    for (list_head_t *(pos) = (head)->next, *(tmp) = (pos)->next; \
         (pos) != (head); \
         (pos) = (tmp), (tmp) = (pos)->next)

/**
 * @brief 逆向安全遍历双向链表（从尾到头推进，专用于 S3 逆序休眠、关机静默与回滚）
 */
#define DEV_LIST_FOR_EACH_PREV_SAFE(pos, tmp, head) \
    for (list_head_t *(pos) = (head)->prev, *(tmp) = (pos)->prev; \
         (pos) != (head); \
         (pos) = (tmp), (tmp) = (pos)->prev)

/* =========================================================================
 * 2. 通用硬件资源描述、设备状态机与跨总线依赖边（DAG）标志
 * ========================================================================= */

/**
 * @brief 通用硬件资源类型枚举
 *
 * 屏蔽固件与总线来源差异（ACPI 静态表 / DSDT _CRS / PCIe BAR / 硬编码），
 * 使上层驱动只需通过统一的 dev_resource_t 获取寄存器基址与中断号。
 */
typedef enum {
    DEV_RES_NONE    = 0, /* 空资源占位符 */
    DEV_RES_MMIO    = 1, /* 物理内存映射 I/O 区间（[start, end] 物理地址闭区间） */
    DEV_RES_IO_PORT = 2, /* x86 传统端口 I/O 区间（[start, end] 端口号闭区间） */
    DEV_RES_IRQ     = 3  /* 中断线资源（[start, end] GSI 或 IRQ 编号闭区间） */
} dev_resource_type_t;

/**
 * @brief 通用硬件资源描述符（采用 [start, end] 闭区间表示，避免 size 溢出 64 位上限）
 */
typedef struct {
    dev_resource_type_t type;  /* 资源类型（MMIO / IO Port / IRQ） */
    uint32              flags; /* 资源属性位掩码（如 WC/UC 缓存属性、电平/边沿触发标志） */
    uint64              start; /* 区间起始物理地址或起始中断号 */
    uint64              end;   /* 区间结束物理地址或结束中断号（单点资源时 end == start） */
    const char8        *name;  /* 可读资源标签（用于调试与日志打印，如 "ioapic-mmio"） */
} dev_resource_t;

/**
 * @brief 设备在核心驱动模型中的生命周期状态机
 *
 * 合法状态迁移路径：
 *   UNREGISTERED --(device_register)--> REGISTERED --(probe 成功)--> BOUND
 *   BOUND --(suspend 成功)--> SUSPENDED --(resume 成功)--> BOUND
 *   REGISTERED / BOUND / SUSPENDED --(device_unregister)--> REMOVING --> UNREGISTERED
 */
typedef enum {
    DEV_STATE_UNREGISTERED = 0, /* 初始态或已彻底注销，不在全局树与总线链表中 */
    DEV_STATE_REGISTERED   = 1, /* 已入树并挂入总线，等待或尚未匹配到可用驱动 */
    DEV_STATE_BOUND        = 2, /* 已与某驱动完成 match + probe 绑定，处于正常工作态 */
    DEV_STATE_SUSPENDED    = 3, /* 已执行 suspend 回调进入 S3 低功耗休眠态 */
    DEV_STATE_REMOVING     = 4  /* 正在注销/热拔出，拒绝新子设备挂载与新驱动绑定 */
} device_state_t;

/* 跨总线依赖边（device_link_t）行为标志位 */
#define DL_FLAG_PM_ORDER        (1U << 0) /* 电源管理保序：supplier 必先于 consumer 唤醒、晚于其休眠 */
#define DL_FLAG_STATELESS       (1U << 1) /* 无状态纯依赖边：不干预 probe，随任一端注销自动回收 */

/* =========================================================================
 * 3. 核心四支柱：bus_t、driver_t、device_class_t、device_t 与 device_link_t
 * ========================================================================= */

struct bus_t;
struct driver_t;
struct device_class_t;
struct device_t;
struct device_link_t;

/**
 * @brief 轻量级跨总线依赖边（DAG 有向边：supplier -> consumer）
 *
 * 典型用例：
 *   - supplier = ioapic0（platform_bus），consumer = hpet0（platform_bus，非 FSB 模式）
 *   - supplier = iommu0（platform_bus），consumer = nvme0（pcie_bus）
 * 生命周期：
 *   - 边创建时会同时对 supplier 和 consumer 执行 device_get() 持有引用，防止野指针；
 *   - 任一端设备调用 device_unregister() 时，核心层自动清理关联边并释放引用与内存。
 */
typedef struct device_link_t {
    struct device_t *supplier;      /* 上游供应者设备（提供底层中断/IOMMU/电源服务） */
    struct device_t *consumer;      /* 下游消费者设备（依赖上述服务的硬件设备） */
    uint32           flags;         /* DL_FLAG_* 组合标志 */
    list_head_t      supplier_node; /* 挂入 supplier->links_to_consumers 链表 */
    list_head_t      consumer_node; /* 挂入 consumer->links_to_suppliers 链表 */
} device_link_t;

/**
 * @brief 跨总线功能设备类抽象（对应 Linux /sys/class/）
 *
 * 按设备对外提供的软件功能归类，使文件系统、网络栈、中断核心等上层子系统
 * 无需关心设备挂在 PCIe、USB 还是 Platform 总线上。
 */
typedef struct device_class_t {
    const char *name;                               /* 功能类唯一名称（如 "irqchip", "clock", "block"） */
    uint32       lock;                               /* 保护本类 devices 链表的关中断自旋锁 */

    int32      (*dev_added)(struct device_t *dev);   /* 可选：有设备加入此类时的通知钩子（无锁回调） */
    void       (*dev_removed)(struct device_t *dev); /* 可选：有设备移出此类时的通知钩子（无锁回调） */

    list_head_t  devices;                            /* 横向链表头：归属本类的所有 device_t (class_node) */
    uint32       dev_count;                          /* 本类当前挂载的设备总数 */
    list_head_t  class_node;                         /* 挂入全局功能类总表 g_class_list */
} device_class_t;

/**
 * @brief 总线抽象契约（如 platform_bus / pcie_bus / usb_bus / acpi_bus / cpu_bus）
 *
 * 每条总线独立维护两条横向链表（devices 与 drivers），并通过 match() 函数
 * 实现该总线专属的硬件 ID / 兼容字符串匹配逻辑。
 */
typedef struct bus_t {
    const char *name;       /* 总线全局唯一名称（如 "platform", "pcie", "usb"） */
    uint32       lock;       /* 保护本总线 devices/drivers 链表的关中断自旋锁 */

    /**
     * @brief 总线专属匹配回调（必填）
     * @param dev 待匹配的设备节点
     * @param drv 候选驱动对象
     * @return boolean 匹配命中返回 TRUE，否则返回 FALSE
     */
    boolean (*match)(struct device_t *dev, struct driver_t *drv);

    /**
     * @brief 可选：总线级 probe 包装钩子
     * @note  若非 NULL，核心层将调用 bus->probe(dev)（由总线内部准备通用硬件环境后再转调
     *        dev->driver->probe）；若为 NULL，核心层直接调用 dev->driver->probe(dev)。
     */
    int32   (*probe)(struct device_t *dev);

    /**
     * @brief 可选：总线级 remove 包装钩子（为 NULL 时核心层直接调用 dev->driver->remove）
     */
    void    (*remove)(struct device_t *dev);

    /**
     * @brief 可选：总线级 shutdown 钩子（优先于驱动 shutdown 执行）
     */
    void    (*shutdown)(struct device_t *dev);

    list_head_t  devices;    /* 横向链表头：挂在该总线上的所有 device_t (bus_node) */
    list_head_t  drivers;    /* 横向链表头：注册到该总线的所有 driver_t (bus_node) */
    uint32       dev_count;  /* 当前总线上的设备总数 */
    uint32       drv_count;  /* 当前总线上的驱动总数 */

    list_head_t  bus_node;   /* 挂入全局总线总表 g_bus_list */
} bus_t;

/**
 * @brief 驱动抽象基类（具体总线驱动如 platform_driver_t 通过首字段内嵌扩展）
 */
typedef struct driver_t {
    const char  *name;      /* 驱动名称（如 "ioapic", "hpet", "nvme", "xhci"） */
    struct bus_t *bus;       /* 声明该驱动所服务的目标总线 */

    /* 标准驱动生命周期多态接口（均保证在释放全部全局锁与总线锁后调用） */
    int32 (*probe)(struct device_t *dev);    /* 匹配成功后初始化硬件、映射资源（返回 0 成功） */
    void  (*remove)(struct device_t *dev);   /* 热拔出或驱动卸载时停机并释放驱动私有资源 */
    int32 (*suspend)(struct device_t *dev);  /* S3 休眠前保存寄存器并静默硬件（返回 0 成功） */
    int32 (*resume)(struct device_t *dev);   /* S3 唤醒后恢复硬件寄存器配置（返回 0 成功） */
    void  (*shutdown)(struct device_t *dev); /* 系统关机/重启前彻底关闭 DMA 与中断输出 */

    list_head_t   bus_node;  /* 挂入 bus->drivers 双向链表 */
} driver_t;

/**
 * @brief 全局通用设备节点基类（所有物理/虚拟设备均须内嵌此结构）
 */
typedef struct device_t {
    char8                  name[DEVICE_NAME_MAX]; /* 设备实例名（如 "ioapic0", "hpet0", "0000:00:14.0"） */
    uint32                 id;                    /* 全局唯一递增设备 ID（0 保留给虚拟根节点 root） */
    device_state_t         state;                 /* 当前生命周期状态（DEV_STATE_*） */
    uint8                  pm_mark;               /* 内部 S3 DAG 拓扑排序临时三色标记（0未访/1在栈/2完成） */
    uint32                 lock;                  /* 单设备级状态与绑定保护自旋锁 */
    volatile uint32        ref_count;             /* 原子引用计数（归零时自动调用 release 析构防 UAF） */

    /* ---- 视图 1：纵向物理拓扑树（跨总线通用） ---- */
    struct device_t       *parent;                /* 父设备指针（注册时传 NULL 则自动挂载到 root） */
    list_head_t            children;              /* 子设备哨兵链表头（串联子设备的 sibling） */
    list_head_t            sibling;               /* 兄弟节点（挂入 parent->children） */

    /* ---- 视图 2：横向总线归属与驱动绑定 ---- */
    struct bus_t          *bus;                   /* 归属的总线对象（纯容器节点可为 NULL） */
    struct driver_t       *driver;                /* 已绑定的驱动指针（未绑定时为 NULL） */
    list_head_t            bus_node;              /* 挂入 bus->devices 双向链表 */

    /* ---- 视图 3：横向跨总线功能类 ---- */
    struct device_class_t *dev_class;             /* 归属的软件功能类（如 g_irqchip_class，可为 NULL） */
    list_head_t            class_node;            /* 挂入 dev_class->devices 双向链表 */

    /* ---- 视图 4：轻量级跨总线依赖图（DAG 有向边） ---- */
    list_head_t            links_to_suppliers;    /* 我依赖的上游供应者列表（device_link_t.consumer_node） */
    list_head_t            links_to_consumers;    /* 依赖我的下游消费者列表（device_link_t.supplier_node） */

    /* ---- 全局注册序链表（天然满足父严格先于子，无 DAG 边时 S3 走免递归 O(N) 快路径） ---- */
    list_head_t            all_node;              /* 挂入 g_device_all_list */

    /* ---- 现代硬件跨总线元数据（NUMA / IOMMU / 驱动私有上下文） ---- */
    int32                  numa_node;             /* 亲和的 NUMA 节点编号（DEV_NUMA_NONE 表示无关） */
    void                  *iommu_domain;          /* 预留：Intel VT-d / AMD-Vi DMA 重映射域句柄 */
    void                  *driver_data;           /* 驱动在 probe() 中绑定的私有控制结构体指针 */

    /**
     * @brief 可选：对象析构释放回调（当 ref_count 原子减至 0 时自动调用）
     * @note  动态 kzalloc 分配的设备应在此释放自身内存；静态全局变量设备可置 NULL。
     */
    void (*release)(struct device_t *dev);
} device_t;

/* =========================================================================
 * 4. 对外核心 API 声明
 * ========================================================================= */

/** 初始化设备树根节点及总线/功能类/DAG 总表（零动态分配，由 device_core_init 调用） */
void device_core_setup(void);

/** 完整设备模型子系统启动入口（实现于 init/device_core_init.c，注册内置总线与 5 个基础功能类） */
void device_core_init(void);

/** 获取全局设备树虚拟根节点指针（root_dev） */
device_t *device_get_root(void);

/* -------------------- 4.1 原子引用计数管理 -------------------- */

/** 递增设备原子引用计数，并返回 dev 自身便于链式赋值 */
device_t *device_get(device_t *dev);

/** 递减设备原子引用计数；若归零且设置了 release 回调，则立即执行析构释放 */
void device_put(device_t *dev);

/* -------------------- 4.2 总线管理接口 -------------------- */

/** 注册一条新总线到全局总线管理器（成功返回 0，参数非法或重名返回 -1） */
int32 bus_register(bus_t *bus);

/** 按总线名称查找已注册的总线对象（未找到返回 NULL） */
bus_t *bus_find_by_name(const char8 *name);

/** 无锁安全遍历指定总线上的全部设备（回调期间已放锁并持有引用；fn 返回非 0 时提前终止） */
int32 bus_for_each_device(bus_t *bus, int32 (*fn)(device_t *dev, void *ctx), void *ctx);

/* -------------------- 4.3 跨总线功能类（device_class_t）接口 -------------------- */

/** 注册一个跨总线功能设备类（成功返回 0，非法或重名返回 -1） */
int32 device_class_register(device_class_t *cls);

/** 按名称查找已注册的功能设备类（未找到返回 NULL） */
device_class_t *device_class_find_by_name(const char8 *name);

/** 将设备挂入指定功能类（若原属其他类则先摘除；成功触发 cls->dev_added） */
int32 device_attach_class(device_t *dev, device_class_t *cls);

/** 将设备从当前所属功能类安全摘除（触发 cls->dev_removed） */
void device_detach_class(device_t *dev);

/** 无锁安全遍历某功能类下的全部设备（回调期间已放锁并持有引用；fn 返回非 0 时提前终止） */
int32 device_class_for_each(device_class_t *cls, int32 (*fn)(device_t *dev, void *ctx), void *ctx);

/* -------------------- 4.4 轻量级跨总线依赖边（DAG）接口 -------------------- */

/**
 * @brief 建立一条跨总线有向依赖边：supplier -> consumer（内置 DFS 成环检测，严格保证 DAG）
 *
 * @param supplier 上游供应者设备（如 IOAPIC / IOMMU）
 * @param consumer 下游消费者设备（如 HPET / NVMe）
 * @param flags    DL_FLAG_PM_ORDER | DL_FLAG_STATELESS（传 0 默认按 DL_FLAG_PM_ORDER 处理）
 * @return device_link_t* 创建或复用成功返回边指针；自环、成环、参数非法或 OOM 返回 NULL
 */
device_link_t *device_link_add(device_t *supplier, device_t *consumer, uint32 flags);

/** 显式摘除并释放指定依赖边，同时归还对 supplier 与 consumer 的引用计数 */
void device_link_del(device_link_t *link);

/* -------------------- 4.5 设备与驱动注册 / 注销 / 自动匹配闭环 -------------------- */

/** 初始化 device_t 基础字段（链表头、ref_count=1、state=UNREGISTERED、numa_node=-1） */
void device_init_struct(device_t *dev, const char8 *name, device_t *parent, bus_t *bus);

/** 注册设备至全局树与所属总线，并在无锁上下文中自动触发总线 match -> probe 绑定 */
int32 device_register(device_t *dev);

/** 注销设备（级联注销全子树 -> 清理 DAG 边 -> 摘功能类并 remove 驱动 -> 脱链 -> 释放初始引用） */
void device_unregister(device_t *dev);

/** 注册驱动至所属总线，并反向扫描认领该总线上所有尚未绑定的匹配设备 */
int32 driver_register(driver_t *drv);

/** 注销驱动（从总线摘除驱动并自动解绑其名下所有设备） */
void driver_unregister(driver_t *drv);

/* -------------------- 4.6 全局电源管理与关机（树父子序 + DAG 依赖序双重保证） -------------------- */

/** S3 深度休眠：按依赖逆序（子/消费者先于父/供应者）挂起全部设备，任一失败自动回滚唤醒 */
int32 device_suspend_all(void);

/** S3 唤醒恢复：按依赖正序（父/供应者先于子/消费者）恢复全部已休眠设备 */
void device_resume_all(void);

/** 关机/重启前：按拓扑逆序调用各总线或驱动的 shutdown() 静默硬件 */
void device_shutdown_all(void);

/* -------------------- 4.7 调试自省接口 -------------------- */

/** 按缩进树形视图打印全系统设备拓扑（包含总线、驱动、功能类、NUMA、引用计数与 DAG 依赖） */
void device_dump_tree(void);

/** 打印所有已注册总线及其设备/驱动数量统计 */
void bus_dump_all(void);

/** 打印所有已注册跨总线功能类及其挂载设备数统计 */
void device_class_dump_all(void);