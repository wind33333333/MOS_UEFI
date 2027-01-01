#pragma once

#include "../include/list.h"
#include "../include/moslib.h"

/**
 * @file device_core.h
 * @brief MOS_UEFI 全局设备树、总线、驱动、功能类与轻量级 DAG 依赖图核心头文件
 *
 * 架构设计总览（2 层继承 + driver_data 组合 + 零拷贝四视图）：
 *   严格遵循 Linux 内核标准驱动模型，避免 3 层继承导致的枚举层与驱动层耦合：
 *     - 第 1 层（通用基类）：device_t（本文件定义，持有拓扑、总线、功能类、DAG 与 driver_data）；
 *     - 第 2 层（总线设备）：platform_device_t / pcie_device_t / usb_device_t 内嵌 device_t；
 *     - 驱动私有上下文（组合，非继承）：如 ioapic_device_t / hpet_device_t 在 probe() 中动态分配，
 *       通过 dev_set_drvdata(dev, priv) 挂接到 device_t.driver_data，在 remove() 中释放。
 *
 *   每一个注册到系统的总线设备通过其内嵌的 device_t 同时被织入四套正交视图：
 *     1. 纵向物理拓扑树（parent / children / sibling）
 *        - 跨总线表达真实的物理供电、复位与总线桥接层级（例如 root -> pci_host0 -> xhci0 -> usb_kbd0）；
 *        - 负责热拔出时的级联子树卸载，以及父子节点间的引用计数保活。
 *     2. 横向总线链表（bus->devices / bus->drivers via bus_node）
 *        - 按连接协议隔离（platform_bus / pcie_bus / usb_bus / acpi_bus / cpu_bus）；
 *        - 每条总线独立定义 match(dev, drv) 匹配规则，实现“设备先到”与“驱动先到”的双向自动撮合，
 *          并支持 DEV_ERR_PROBE_DEFER 延迟探测以彻底消除模块启动顺序耦合。
 *     3. 横向跨总线功能设备类（dev_class->devices via class_node）
 *        - 对应 Linux /sys/class/ 思想，屏蔽底层总线差异，按对外功能聚合设备
 *          （如 irqchip / clock / block / net / input）。
 *     4. 轻量级跨总线依赖图（DAG：links_to_suppliers / links_to_consumers）
 *        - 解决“两设备在树上无父子关系、但 S3 休眠/唤醒与关机存在严格先后顺序”的现代硬件难题
 *          （如 PCIe NVMe 依赖 Platform IOMMU，非 FSB HPET 依赖 IOAPIC）；
 *        - 创建边时强制执行成环检测，严格维护有向无环图（DAG）不变式。
 *
 * 并发与锁序红线：
 *   - 全局锁 g_dev_tree_lock > 总线锁 bus->lock > 功能类锁 cls->lock > 单设备锁 dev->lock；
 *   - 严禁在持有任何全局锁或总线锁期间回调 drv->probe() / remove() / suspend() / resume()，
 *     因为桥接设备（如 PCIe 主桥、xHCI）在 probe 中必然嵌套调用 device_register() 注册子设备。
 */

/* =========================================================================
 * 1. 全局常量、标准错误码与通用侵入式链表遍历宏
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
 * @brief 延迟探测约定返回码（对齐 Linux -EPROBE_DEFER）
 *
 * 当驱动在 probe() 中发现所依赖的上游供应者（如 IOAPIC / IOMMU / 电源域）尚未就绪时，
 * 释放已申请的局部资源后返回此值；device_core 会将该设备挂入全局延迟探测队列，
 * 每当系统中任意其他设备 probe 成功时自动重试绑定，彻底消除启动初始化顺序耦合。
 */
#define DEV_ERR_PROBE_DEFER     (-517)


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
    const char          *name;  /* 可读资源标签（用于调试与日志打印，如 "ioapic-mmio"） */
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
} device_state_e;

/* 跨总线依赖边（device_link_t）行为标志位 */
#define DL_FLAG_PM_ORDER        (1U << 0) /* 电源管理与关机保序：supplier 先唤醒、晚休眠/关机 */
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
 * 实现该总线专属的硬件 ID / 兼容字符串匹配逻辑；同时提供可选的总线级生命周期包装钩子
 * （probe / remove / suspend / resume / shutdown），便于 PCIe 等总线统一管理 D0/D3hot 与配置空间。
 */
typedef struct bus_t {
    const char *name;       /* 总线全局唯一名称（如 "platform", "pcie", "usb"） */
    uint32       lock;       /* 保护本总线 devices/drivers 链表的关中断自旋锁 */

    /**
     * @brief 总线专属匹配回调（必填）
     * @param dev 待匹配的设备节点
     * @param drv 候选驱动对象
     * @return bool 匹配命中返回 TRUE，否则返回 FALSE
     */
    bool (*match)(struct device_t *dev, struct driver_t *drv);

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
     * @brief 可选：总线级 S3 suspend 包装钩子（例如 PCIe 总线先调驱动 suspend 再切入 D3hot）
     * @note  为 NULL 时核心层直接调用 dev->driver->suspend(dev)。
     */
    int32   (*suspend)(struct device_t *dev);

    /**
     * @brief 可选：总线级 S3 resume 包装钩子（例如 PCIe 总线先切回 D0、恢复 BAR 再调驱动 resume）
     * @note  为 NULL 时核心层直接调用 dev->driver->resume(dev)。
     */
    int32   (*resume)(struct device_t *dev);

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
    int32 (*probe)(struct device_t *dev);    /* 匹配成功后分配驱动私有数据并初始化硬件（返回 0 成功） */
    void  (*remove)(struct device_t *dev);   /* 热拔出或驱动卸载时停机并释放 driver_data 私有内存 */
    int32 (*suspend)(struct device_t *dev);  /* S3 休眠前保存寄存器并静默硬件（返回 0 成功） */
    int32 (*resume)(struct device_t *dev);   /* S3 唤醒后恢复硬件寄存器配置（返回 0 成功） */
    void  (*shutdown)(struct device_t *dev); /* 系统关机/重启前静默 DMA 与中断输出（不释放内存） */

    list_head_t   bus_node;  /* 挂入 bus->drivers 双向链表 */
} driver_t;

/**
 * @brief 全局通用设备节点基类（第 1 层基类，所有总线设备均须内嵌此结构）
 */
typedef struct device_t {
    char                   name[DEVICE_NAME_MAX]; /* 设备实例名（如 "ioapic0", "hpet0", "0000:00:14.0"） */
    uint32                 id;                    /* 全局唯一递增设备 ID（0 保留给虚拟根节点 root） */
    device_state_e         state;                 /* 当前生命周期状态（DEV_STATE_*） */
    uint8                  pm_mark;               /* 内部 S3/关机 DAG 拓扑排序临时三色标记（0/1/2） */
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

    /* ---- 全局注册序链表与延迟探测队列 ---- */
    list_head_t            all_node;              /* 挂入 g_device_all_list（父严格先于子） */
    list_head_t            deferred_node;         /* 挂入 g_deferred_probe_list（DEV_ERR_PROBE_DEFER 队列） */

    /* ---- 现代硬件跨总线元数据（NUMA / IOMMU / 驱动私有组合指针） ---- */
    int32                  numa_node;             /* 亲和的 NUMA 节点编号（DEV_NUMA_NONE 表示无关） */
    void                  *iommu_domain;          /* 预留：Intel VT-d / AMD-Vi DMA 重映射域句柄 */

    /**
     * @brief 驱动私有运行时上下文指针
     *
     * 设计理由：
     *   1. 下沉到基类 device_t 后，suspend/resume/shutdown 等只收 device_t* 的通用回调
     *      可直接通过 dev_get_drvdata(dev) 取回驱动私有数据，无需按总线强转；
     *   2. probe() 失败或 remove() 解绑完成后，device_core.c 自动将其清零防悬空指针；
     *   3. 将“物理设备生命周期”与“驱动私有状态生命周期”彻底解耦，消除 3 层继承。
     */
    void                  *driver_data;

    /**
     * @brief 可选：总线设备对象析构回调（当 ref_count 原子减至 0 时自动调用）
     * @note  仅负责释放总线设备自身（如 platform_device_t），驱动私有数据已在 remove() 中释放。
     */
    void (*release)(struct device_t *dev);
} device_t;

/* =========================================================================
 * 1. 全局核心静态状态
 * ========================================================================= */
typedef struct {
    uint32      lock;                /* 全局树结构锁：保护本结构体下全部链表与状态 */
    bool     defer_running;       /* 延迟探测队列防重入标志 */
    bool     defer_progressed;    /* 本轮延迟探测是否有新绑定进展 */

    uint32      dag_link_count;      /* 当前活跃的跨总线 DAG 依赖边总数 */
    uint32      next_device_id;      /* 全局唯一设备 ID 分配器（0 保留给 root） */

    list_head_t bus_list;            /* 全局已注册总线哨兵链表头 */
    list_head_t class_list;          /* 全局已注册跨总线功能类哨兵链表头 */
    list_head_t device_all_list;     /* 全局设备注册拓扑序链表（父严格先于子） */
    list_head_t deferred_probe_list; /* 全局延迟探测队列（DEV_ERR_PROBE_DEFER） */

    device_t    root_device;         /* 全局设备树虚拟根节点（放末尾避免挤占热字段） */
} device_core_mgr_t;

/* =========================================================================
 * 4. 驱动私有数据标准内联存取器（对齐 Linux dev_set_drvdata / dev_get_drvdata）
 * ========================================================================= */

/**
 * @brief 将驱动在 probe() 中分配的私有上下文指针绑定到通用设备基类
 */
static inline void dev_set_drvdata(device_t *dev, void *data) {
    if (dev != NULL) {
        dev->driver_data = data;
    }
}

/**
 * @brief 从通用设备基类取回已绑定的驱动私有上下文指针（未绑定时返回 NULL）
 */
static inline void *dev_get_drvdata(const device_t *dev) {
    return (dev != NULL) ? dev->driver_data : NULL;
}

/**
 * @brief 内核专用安全字符串判等（专用于总线 match / 设备名 / 兼容字符串匹配）
 *
 * @return bool 两串均非 NULL 且内容完全一致返回 TRUE；任一为 NULL 或内容不同均返回 FALSE
 */
static inline bool dev_str_equal(const char *a, const char *b) {
    return (asm_strcmp(a, b) == 0) ? TRUE : FALSE;
}

/* =========================================================================
 * 5. 对外核心 API 声明
 * ========================================================================= */

/** 完整设备模型子系统启动入口（实现于 init/device_core_init.c，注册内置总线与 5 个基础功能类） */
void device_core_init(void);

/** 获取全局设备树虚拟根节点指针（root_dev） */
device_t *device_get_root(void);

/* -------------------- 5.1 原子引用计数管理 -------------------- */

/** 递增设备原子引用计数，并返回 dev 自身便于链式赋值 */
device_t *device_get(device_t *dev);

/** 递减设备原子引用计数；若归零且设置了 release 回调，则立即执行析构释放 */
void device_put(device_t *dev);

/* -------------------- 5.2 总线管理接口 -------------------- */

/** 注册一条新总线到全局总线管理器（成功返回 0，参数非法或重名返回 -1） */
int32 bus_register(bus_t *bus);

/** 按总线名称查找已注册的总线对象（未找到返回 NULL） */
bus_t *bus_find_by_name(const char *name);

/** 无锁安全遍历指定总线上的全部设备（双节点引用保活防放锁断链；fn 返回非 0 时提前终止） */
int32 bus_for_each_device(bus_t *bus, int32 (*fn)(device_t *dev, void *ctx), void *ctx);

/* -------------------- 5.3 跨总线功能类（device_class_t）接口 -------------------- */

/** 注册一个跨总线功能设备类（成功返回 0，非法或重名返回 -1） */
int32 device_class_register(device_class_t *cls);

/** 按名称查找已注册的功能设备类（未找到返回 NULL） */
device_class_t *device_class_find_by_name(const char *name);

/** 将设备挂入指定功能类（若原属其他类则先摘除；成功触发 cls->dev_added） */
int32 device_attach_class(device_t *dev, device_class_t *cls);

/** 将设备从当前所属功能类安全摘除（触发 cls->dev_removed） */
void device_detach_class(device_t *dev);

/** 无锁安全遍历某功能类下的全部设备（双节点引用保活防放锁断链；fn 返回非 0 时提前终止） */
int32 device_class_for_each(device_class_t *cls, int32 (*fn)(device_t *dev, void *ctx), void *ctx);

/* -------------------- 5.4 轻量级跨总线依赖边（DAG）接口 -------------------- */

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

/* -------------------- 5.5 设备与驱动注册 / 注销 / 自动匹配闭环 -------------------- */

/** 初始化 device_t 基础字段（链表头、ref_count=1、state=UNREGISTERED、numa_node=-1） */
void device_init_struct(device_t *dev, const char *name, device_t *parent, bus_t *bus);

/** 注册设备至全局树与所属总线，并在无锁上下文中自动触发总线 match -> probe 绑定 */
int32 device_register(device_t *dev);

/** 注销设备（级联注销全子树 -> 清理延迟队列与 DAG 边 -> 摘功能类并 remove -> 脱链释放） */
void device_unregister(device_t *dev);

/** 注册驱动至所属总线，并反向扫描认领该总线上所有尚未绑定的匹配设备 */
int32 driver_register(driver_t *drv);

/** 注销驱动（从总线摘除驱动并自动解绑其名下所有设备） */
void driver_unregister(driver_t *drv);

/** 手动触发一次全局延迟探测队列重试（通常由核心层在任意 probe 成功后自动触发） */
void device_trigger_deferred_probes(void);

/* -------------------- 5.6 全局电源管理与关机（树父子序 + DAG 依赖序双重保证） -------------------- */

/** S3 深度休眠：按依赖逆序（子/消费者先于父/供应者）挂起全部设备，任一失败自动回滚唤醒 */
int32 device_suspend_all(void);

/** S3 唤醒恢复：按依赖正序（父/供应者先于子/消费者）恢复全部已休眠设备 */
void device_resume_all(void);

/** 关机/重启前：按树父子序 + DAG 依赖逆序调用各总线或驱动的 shutdown() 静默硬件 */
void device_shutdown_all(void);

/* -------------------- 5.7 调试自省接口（均带 g_dev_tree_lock 并发保护） -------------------- */

/** 按缩进树形视图打印全系统设备拓扑（包含总线、驱动、功能类、NUMA、引用计数与 DAG 依赖） */
void device_dump_tree(void);

/** 打印所有已注册总线及其设备/驱动数量统计 */
void bus_dump_all(void);

/** 打印所有已注册跨总线功能类及其挂载设备数统计 */
void device_class_dump_all(void);