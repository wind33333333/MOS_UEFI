#pragma once

#include "../include/buddy.h"
#include "moslib.h"
#include "vmm.h"
#include "list.h"
#include "../x64/numa_node.h"

/* =========================================================================
 * 1. SLUB 分配器核心配置常量（纯 order-0 单页引擎）
 * ========================================================================= */

/** SLUB 最大支持对象尺寸：2 KB（单张 4 KB 页至少容纳 2 个对象，全系恒为 order=0） */
#define SLUB_MAX_OBJECT_SIZE    2048U

/** kmalloc 通用缓存池档位数：8, 16, 32, 64, 128, 256, 512, 1K, 2K（共 9 档） */
#define KMALLOC_CACHE_SIZE      9U

/** kmalloc 经 Buddy 直通支持的最大单次分配尺寸：4 MB（order = 10） */
#define KMALLOC_MAX_SIZE        (4ULL * 1024ULL * 1024ULL)

/** 各 NUMA 节点 partial_list 保留的最小空页滞回阈值（防止高频向 Buddy 分配/释放抖动） */
#define SLUB_MIN_PARTIAL        2U

/* =========================================================================
 * 2. SLUB 三级分层数据结构（全动态 NUMA 节点柔性数组 + 64 B 缓存行隔离）
 * ========================================================================= */

/**
 * @brief L1 每核私有无锁缓存（高频热路径，仅关本核中断，不加自旋锁）
 *
 * 严格所有权不变量（当 page != NULL 时，page 必然带有 PG_SLUB_FROZEN）：
 *   - 本核 alloc / free 快路径只读写 freelist，绝不触碰 page->using_count 与 page->free_list；
 *   - 远程核 free 慢路径在持有 node->list_lock 下修改 page->free_list 与 page->using_count；
 *   - 恒满足：live_objects + len(c->freelist) + len(page->free_list) == object_per_slub。
 */
typedef struct kmem_cache_cpu_t {
    void   *freelist;  /* 当前独占 4 KB Slab 页内的本核空闲对象单链表头 */
    page_t *page;      /* 当前独占的活跃 4 KB Slab 页描述符（NULL 表示尚未绑定页） */
} kmem_cache_cpu_t;

/**
 * @brief L2 NUMA 节点级共享后备池（64 字节对齐，彻底杜绝跨节点 list_lock 伪共享）
 */
typedef struct kmem_cache_node_t {
    uint32      list_lock;    /* 保护 partial_list 及本节点非冻结页的 free_list / using_count */
    uint32      nr_partial;   /* 当前挂在 partial_list 上的半满/滞回空 Slab 页数量 */
    list_head_t partial_list; /* 本 NUMA 节点可被同节点各核领用的半满 Slab 双向链表 */
} __attribute__((aligned(64))) kmem_cache_node_t;

/**
 * @brief SLUB 缓存池描述符（内置 9 档 kmalloc 池与自定义缓存池统一变长结构）
 *
 * 内存布局（基于 C99 柔性数组）：
 *   - 头部只读元数据独占首条 64 B Cache Line（sizeof(kmem_cache_t) == 64）；
 *   - node[0 .. nr_nodes - 1] 各独占 1 条 64 B Cache Line，按实测 numa_info.nr_possible_nodes
 *     动态分配，彻底消除编译期固定节点浪费与跨节点锁伪共享。
 */
typedef struct kmem_cache_t {
    const char        *name;            /* 缓存池名称（调试与日志观测用） */
    uint32             object_size;     /* 向上对齐后的单个对象步长（8 .. 2048 B，2 的幂） */
    uint32             object_per_slub; /* 单张 4 KB 页可切分的对象总数（2 .. 512） */
    kmem_cache_cpu_t  *cpu_slub;        /* L1 每核私有快路径（alloc_percpu 分配的 0 基址偏移指针） */
    uint32             nr_nodes;        /* 动态分配的 NUMA 节点槽位数（与 nr_possible_nodes 一致） */

    /* L2 按 NUMA 节点隔离的动态共享后备池（C99 柔性数组，编译器自动对齐至 64 字节边界） */
    kmem_cache_node_t  node[];
} kmem_cache_t;

/* =========================================================================
 * 3. 对外核心 API 声明（本地热路径直达，跨节点统一使用 uint32 nid）
 * ========================================================================= */

/** SLUB 子系统启动期初始化（从 Buddy 切片构建内置 9 档通用 kmalloc 池） */
void          slub_init(void);

/** 创建自定义 SLUB 对象缓存池（object_size 须在 1 .. 2048 B 之间，失败返回 NULL） */
kmem_cache_t *kmem_cache_create(const char *cache_name, uint32 object_size);

/** 销毁由 kmem_cache_create 创建的动态缓存池（调用方须确保所有对象已释放） */
int32         kmem_cache_destroy(kmem_cache_t *cache);

/** 从指定缓存池在本地 NUMA 节点分配一个对象（独立纯本地热路径，零多余分支） */
void         *kmem_cache_alloc(kmem_cache_t *cache);

/** 从指定缓存池在目标 NUMA 节点 nid 上分配一个对象（支持跨节点代分配，OOM 返回 NULL） */
void         *kmem_cache_alloc_node(kmem_cache_t *cache, uint32 nid);

/** 将对象归还至指定缓存池（本核无锁快路径 / 跨核按 page->nid 精准归还） */
int32         kmem_cache_free(kmem_cache_t *cache, void *object);

/** 通用内核本地节点动态分配：<= 2 KB 直达 kmem_cache_alloc，> 2 KB 直通本地 Buddy */
void         *kmalloc(uint64 size);

/** 通用内核跨节点动态分配：<= 2 KB 走 kmem_cache_alloc_node，> 2 KB 直通目标 Buddy */
void         *kmalloc_node(uint64 size, uint32 nid);

/** 通用内核内存释放：自动识别 PG_SLUB 分流至 SLUB 或 Buddy */
int32         kfree(void *va);

/** 通用内核本地节点清零分配（直达 kmalloc） */
static inline void *kzalloc(uint64 size) {
    if (size == 0ULL) return NULL;
    void *ptr = kmalloc(size);
    if (ptr != NULL) asm_mem_set(ptr, 0, size);
    return ptr;
}

/** 通用内核指定 NUMA 节点清零分配（直达 kmalloc_node） */
static inline void *kzalloc_node(uint64 size, uint32 nid) {
    if (size == 0ULL) return NULL;
    void *ptr = kmalloc_node(size, nid);
    if (ptr != NULL) asm_mem_set(ptr, 0, size);
    return ptr;
}

/** 分配 64 字节缓存行对齐并清零的 DMA 内存（2 次幂档位天然保证 >= 64 B 对齐） */
static inline void *kzalloc_dma(uint64 size) {
    return kzalloc(align_up(size, 64ULL));
}

/* Direct Map 线性直接映射区物理/虚拟地址极速换算 */
static inline uint64 va_to_pa(void *va) { return (uint64)va - vm_layout.direct_map_start; }
static inline void  *pa_to_va(uint64 pa) { return (void *)(pa + vm_layout.direct_map_start); }