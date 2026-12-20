#pragma once
#include "moslib.h"
#include "../include/vmm.h"
#include "list.h"
#include "../x64/numa_node.h"

/* =========================================================================
 * 1. 伙伴系统核心常量与页状态标志位
 * ========================================================================= */

/** 伙伴系统支持的最大阶数（order = 10 对应 4 KB * 2^10 = 4 MB 连续物理块） */
#define MAX_ORDER               10U

/** page_t.flags 状态标志位定义（uint32，通过 (1U << 标志位) 读写） */
#define PG_LOCKED               0U   /* 页面被内核强锁，禁止换出 */
#define PG_SLUB                 1U   /* 页面已交由 SLUB 分配器管理 */
#define PG_HEAD                 2U   /* 复合页面（Compound Page）的首页 */
#define PG_BUDDY                3U   /* 页面当前处于闲置态，挂在伙伴系统空闲链表中 */
#define PG_PCP                  4U   /* 页面当前缓存在某核 Per-CPU 单页缓存链表中 */
#define PG_RESERVED             5U   /* 固件 / 低 1 MB / MMIO 不可释放保留页 */
#define PG_SLUB_FROZEN          6U   /* SLUB 冻结态：正被某核 kmem_cache_cpu_t 独占 */

/** Per-CPU 单页缓存（PCP）自适应水位线参数 */
#define PCP_BATCH_MIN           8U   /* 极小内存节点下的最小批处理页数 */
#define PCP_BATCH_MAX           64U  /* 大内存节点下的最大批处理页数 */
#define PCP_HIGH_FACTOR         6U   /* 高水位倍率：high = batch * 6（典型值 32 / 192） */

/* =========================================================================
 * 2. 核心物理页描述符（严格 64 字节对齐，适配单条 CPU Cache Line）
 * ========================================================================= */

struct kmem_cache_t;
typedef struct page_t {
    /* ================= 1. 公共头部：0x00 .. 0x0F (16 B，全生命周期有效) ================= */
    uint32 flags;         /* 0x00 (4 B): 页状态标志位集合（Bit 0..31） */
    uint32 nid;           /* 0x04 (4 B): 所属逻辑 NUMA 节点 ID */
    uint32 refcount;      /* 0x08 (4 B): 原子引用计数（Buddy / COW / 页缓存共用） */
    uint8  order;         /* 0x0C (1 B): 页块阶数（0 .. MAX_ORDER） */
    uint8  page_type;     /* 0x0D (1 B): 预留页类型标签（常规/SLUB/页表/DMA 等） */

    /* ================= 2. 公共链表槽：0x10 .. 0x1F (16 B) ================= */
    union {
        list_head_t list;          /* 0x10 (16 B): Buddy / PCP / SLUB partial / LRU 链表 */
        uint64      compound_head; /* 0x10 (8 B):  复合页尾页父指针（Bit 0 = 1 标识尾页） */
    };

    /* ================= 3. 互斥子系统专属区：0x20 .. 0x3F (整整 32 B) ================= */
    union {
        /* 视图 A：SLUB 分配器专属（仅用 18 B，保留现有全部成员名，零代码侵入） */
        struct {
            void                *free_list;   /* 0x20 (8 B): SLUB 页内共享空闲对象单链表头 */
            struct kmem_cache_t *slub_cache;  /* 0x28 (8 B): SLUB 所属缓存池控制块指针 */
            uint16               using_count; /* 0x30 (2 B): 当前 Slab 页已用对象数（<= 512） */
            uint16               free_count;  /* 0x32 (2 B): 可选保留（当前 slub.c 未使用，可删） */
        };
        /* 视图 B：未来用户态匿名页 / COW / VFS 页缓存专属（占满 32 B） */
        /* 视图 C：未来 VMM 页表页专属（可直接优化你的 vmm_unmap_tree_range） */

    };
} __attribute__((aligned(64))) page_t;


/* =========================================================================
 * 3. 动态 NUMA Zone、全局伙伴系统与 Per-CPU 单页缓存结构
 * ========================================================================= */

/** 单一阶数（order）的空闲物理页块双向链表 */
typedef struct {
    list_head_t list;
    uint32      count;
} free_area_t;

/**
 * @brief 单个 NUMA 节点的伙伴管理区（64 字节对齐，杜绝跨节点自旋锁伪共享）
 */
typedef struct {
    uint32       lock;                     /* SMP + IRQ 并发自旋锁 */
    uint32       fallback_count;           /* 有效降级备选节点总数（<= buddy_system.nr_nodes） */
    free_area_t  free_area[MAX_ORDER + 1]; /* 0 .. MAX_ORDER 阶空闲链表 */
    uint64       free_pages_count;         /* 本节点实时空闲 4 KB 页总数 */

    /**
     * 预计算的按 SLIT 物理距离升序排列的降级路由表（动态切片，长度 nr_nodes）：
     *   - fallback_nids[0] 恒为本节点；
     *   - fallback_nids[1 .. fallback_count - 1] 为按距离升序排列的其余在线节点。
     */
    uint32      *fallback_nids;
} __attribute__((aligned(64))) numa_zone_t;

/**
 * @brief 全局动态 NUMA 伙伴系统控制块
 *
 * zones 与 fallback_pool 均在 buddy_system_init() 中按 numa_info.nr_possible_nodes
 * 经 memblock_alloc 精确动态分配，彻底摆脱编译期固定节点上限。
 */
typedef struct {
    page_t      *vmemmap;       /* 全局 struct page 线性数组虚拟基址 */
    uint32       nr_nodes;      /* 动态分配的 NUMA Zone 总数（>= 1，等于 nr_possible_nodes） */
    numa_zone_t *zones;         /* 动态每节点 Zone 数组（长度 nr_nodes，64 B 对齐） */
    uint32      *fallback_pool; /* 所有 Zone 共享的扁平降级路由表存储池（nr_nodes * nr_nodes） */
} buddy_system_t;

/**
 * @brief Per-CPU 单页缓存（64 字节对齐，彻底杜绝多核伪共享）
 */
typedef struct {
    list_head_t list;           /* 本核私有 Order 0 空闲页双向链表（头热尾冷） */
    uint32      count;          /* 当前缓存的 4 KB 页数量 */
    uint32      high;           /* 高水位阈值（count >= high 触发批量回流；0 表示未激活） */
    uint32      batch;          /* 单次批量填充 / 回流的页数 */
    uint64      alloc_hits;     /* 统计：无锁快路径分配命中次数 */
    uint64      free_hits;      /* 统计：无锁快路径回收命中次数 */
} __attribute__((aligned(64))) pageset_t;

extern buddy_system_t buddy_system;
extern pageset_t      percpu_pageset;

/* =========================================================================
 * 4. 高频内联页属性与地址换算原语
 * ========================================================================= */

/**
 * @brief 设置 page_t 归属的逻辑 NUMA 节点 ID
 */
static inline void set_page_nid(page_t *page, uint32 nid) {
    page->nid = nid;
}

/**
 * @brief 获取 page_t 归属的逻辑 NUMA 节点 ID
 */
static inline uint32 page_to_nid(page_t *page) {
    return page->nid;
}

/**
 * @brief 清空页状态标志位并写入归属逻辑 NUMA 节点 ID
 */
static inline void page_reset_flags_keep_nid(page_t *page, uint32 nid) {
    page->flags = 0U;
    page->nid   = nid;
}

/** page_t 指针 -> 物理地址（4 KB 对齐） */
static inline uint64 page_to_pa(page_t *page) {
    return (uint64)(page - (page_t *)vm_layout.vmemmap_start) << 12;
}

/** 物理地址 -> page_t 指针 */
static inline page_t *pa_to_page(uint64 pa) {
    return (page_t *)vm_layout.vmemmap_start + (pa >> 12);
}

/** 获取复合大页的首页 page_t（传入尾页时自动剥离最低位标志回溯首页） */
static inline page_t *compound_head(page_t *page) {
    uint64 head = page->compound_head;
    if ((head & 1ULL) != 0ULL) {
        return (page_t *)(head - 1ULL);
    }
    return page;
}

/* =========================================================================
 * 5. 伙伴系统对外接口声明
 * ========================================================================= */

/** 启动期初始化 vmemmap、动态 NUMA Zones、路由表及接管 memblock 空闲页 */
void buddy_system_init(void);

/** 基于 numa_info 在线位图与 SLIT 距离矩阵重建各 Zone 降级路由表（支持热插拔后重算） */
void buddy_build_zonelists(void);

/** 按当前 CPU 所属 NUMA 节点物理内存规模自适应初始化本核 PCP 水位 */
void buddy_pcp_init_cpu(void);

/** 主动排空当前 CPU 本地 PCP 缓存（用于 CPU 下线或内存紧急回收） */
void pcp_drain_local(void);

/** 在指定 NUMA 节点分配 2^order 个连续 4 KB 页（传 NUMA_NO_NODE 走本地节点） */
page_t *buddy_alloc_pages_node(uint8 order, uint32 nid);

/** 在本地 NUMA 节点分配 2^order 个连续 4 KB 页 */
static inline page_t *buddy_alloc_pages(uint8 order) {
    return buddy_alloc_pages_node(order, NUMA_NO_NODE);
}

/** 持锁态伙伴融合释放原语（供内部与启动交接使用） */
void __buddy_free_locked(numa_zone_t *zone, page_t *page, uint8 order, uint32 nid);

/** 释放由 buddy_alloc_pages(_node) 分配的物理页块（含原子引用计数与 Double-Free 防护） */
void buddy_free_pages(page_t *page);

/** 启动期专用交接接口：将 memblock 移交的 2^order 块清洗后直接入库伙伴系统 */
void buddy_init_free_block(page_t *page, uint32 order, uint32 nid);