#pragma once

#include "../x64/cpu.h"
#include "vmm.h"

/* =========================================================================
 * 1. 静态 Per-CPU 变量段属性修饰宏
 * ========================================================================= */

/* 置顶变量（锁死在每核窗口偏移 0，专用于 cpu_control_block_t） */
#define PERCPU_FIRST            __attribute__((section(".percpu_first")))

/* 常规静态 Per-CPU 变量（同时支持定义与 extern 声明） */
#define PERCPU                  __attribute__((section(".percpu")))

/* 指定字节对齐的静态 Per-CPU 变量（如 64 B 缓存行对齐） */
#define PERCPU_ALIGNED(align)   __attribute__((section(".percpu_aligned"), aligned(align)))

/* =========================================================================
 * 2. 核心架构常量与空页滞回缓冲水位
 * ========================================================================= */

/* 单核固定 Per-CPU 虚拟窗口大小：128 MB (1ULL << 27) */
#define PERCPU_WINDOW_SHIFT     27U
#define PERCPU_WINDOW_SIZE      (1ULL << PERCPU_WINDOW_SHIFT)

/* 最小分配粒度：8 字节（位图中 1 bit 代表 8 字节） */
#define PCPU_MIN_ALLOC_SHIFT    3U
#define PCPU_MIN_ALLOC_SIZE     (1U << PCPU_MIN_ALLOC_SHIFT)

/* 单次动态分配最大尺寸与最大对齐限制：32 KB（严格小于 256 KB 单目录跨度） */
#define PCPU_MAX_ALLOC_SIZE     (32U * 1024U)
#define PCPU_MAX_ALLOC_ALIGN    (32U * 1024U)

/* Per-CPU 数据页统一页表属性（纯 4 KB 不可执行内核读写页） */
#define PCPU_PAGE_FLAGS         (PAGE_KERNEL_DATA_RW | SW_FLAG_MAX_4K)

/*
 * 空页滞回缓冲高低水位（单核口径 4 KB 页数）：
 *   - 超过 HIGH 时触发高地址优先批量回收，一次性回落至 LOW；
 *   - 在 [LOW, HIGH] 滞回带内保留已映射空页，供高频分配零页表开销复用。
 */
#define PCPU_EMPTY_PAGES_LOW    4U
#define PCPU_EMPTY_PAGES_HIGH   16U

/* =========================================================================
 * 3. 两级双位图几何常量（256 KB 目录跨度）
 * ========================================================================= */

#define PCPU_PAGE_SHIFT          12U
#define PCPU_PAGE_SIZE           (1ULL << PCPU_PAGE_SHIFT)

#define PCPU_BMAP_SPAN_SHIFT     18U
#define PCPU_BMAP_SPAN_SIZE      (1U << PCPU_BMAP_SPAN_SHIFT)
#define PCPU_BMAP_SPAN_MASK      (PCPU_BMAP_SPAN_SIZE - 1U)

/* 单目录对应 32768 个 8 B 单元：alloc_map 与 bound_map 各占 4 KB，合为 1 块 order-1 (8 KB) 连续页 */
#define PCPU_BMAP_BITS           (PCPU_BMAP_SPAN_SIZE >> PCPU_MIN_ALLOC_SHIFT) /* 32768 bit */
#define PCPU_BMAP_WORDS          (PCPU_BMAP_BITS >> 6)                         /* 512 个 uint64 */

/* 单张 4 KB 数据页对应 512 bit = 8 个 uint64 = 64 B（严格占满 1 条缓存行） */
#define PCPU_BITS_PER_PAGE_SHIFT 9U
#define PCPU_BITS_PER_PAGE       (1U << PCPU_BITS_PER_PAGE_SHIFT)              /* 512 bit */
#define PCPU_PAGES_PER_DIR       (PCPU_BMAP_SPAN_SIZE >> PCPU_PAGE_SHIFT)      /* 64 页 */

/* 一级目录总数：128 MB / 256 KB = 512 项；全局摘要掩码占 8 个 uint64 = 64 B（1 条缓存行） */
#define PCPU_DIR_COUNT           ((uint32)(PERCPU_WINDOW_SIZE >> PCPU_BMAP_SPAN_SHIFT)) /* 512 */
#define PCPU_MASK_WORDS          (PCPU_DIR_COUNT >> 6)                                  /* 8 */

/* =========================================================================
 * 4. 核心数据结构定义（全缓存行精准对齐，零跨行分裂）
 * ========================================================================= */

/*
 * 一级目录项（严格 32 字节，2 项精准填满 1 条 64 B 缓存行）：
 *   bmap          : 连续 8 KB (order-1) 页；[0..511] 为 alloc_map，[512..1023] 为 bound_map；
 *                   NULL 表示目录未激活或为满载静态前缀目录
 *   populated_map : 64-bit 页挂载掩码，第 pg 位为 1 表示第 pg 张 4 KB 页已全核挂载
 *   empty_map     : 64-bit 滞回空页掩码（恒为 populated_map 子集），1 表示已挂载且全空
 *   free_bits     : 目录内当前空闲 8 B 单元数（0 .. 32768）
 *   first_free    : 最低空闲位下标（全满时为 32768）
 *   high_water    : 精确高水位游标，[high_water, 32768) 区间恒为空，支撑 O(1) Bump 快路径
 *   contig_hint   : 惰性最大连续空闲上界（永不低估，用于零访存剪枝跳过碎片目录）
 */
typedef struct pcpu_dir_entry_t {
    uint64 *bmap;
    uint64  populated_map;
    uint64  empty_map;
    uint16  free_bits;
    uint16  first_free;
    uint16  high_water;
    uint16  contig_hint;
} pcpu_dir_entry_t;

/* 从单指针 bmap 零开销派生双位图基址 */
#define PCPU_ALLOC_MAP(dir)  ((dir)->bmap)
#define PCPU_BOUND_MAP(dir)  ((dir)->bmap + PCPU_BMAP_WORDS)

/*
 * Per-CPU 分配器统一管理控制块（常驻核心 .bss）：
 *   - 缓存行 0     : 仅保留真正参与算法判定的 3 个 32 位控制字段（12 B），零冗余统计开销
 *   - 缓存行 1 ~ 3 : 三条 64 B 目录摘要掩码各自强制 64 B 对齐，零跨行分裂
 *   - 缓存行 4 起  : 512 * 32 B = 16 KB 一级目录数组，天然 64 B 对齐
 */
typedef struct pcpu_mgr_t {
    uint32           lock;           /* 子系统并发自旋锁 */
    uint32           empty_4k_pages; /* 单核口径下滞回缓冲中的 4 KB 空页数 */
    uint32           static_end_off; /* 静态区结束字节偏移（free_percpu 防误释放边界） */

    uint64           avail_mask[PCPU_MASK_WORDS]     __attribute__((aligned(64))); /* 已激活且未满目录 */
    uint64           uninit_mask[PCPU_MASK_WORDS]    __attribute__((aligned(64))); /* 未激活纯动态目录 */
    uint64           empty_dir_mask[PCPU_MASK_WORDS] __attribute__((aligned(64))); /* 持有滞回空页目录 */

    pcpu_dir_entry_t dirs[PCPU_DIR_COUNT];
} pcpu_mgr_t;

/* =========================================================================
 * 5. 跨文件共享的基础位图与地址换算内联原语
 * ========================================================================= */

static inline void pcpu_mask_set(uint64 *mask, uint32 idx) {
    mask[idx >> 6] |= (1ULL << (idx & 63U));
}

static inline void pcpu_mask_clear(uint64 *mask, uint32 idx) {
    mask[idx >> 6] &= ~(1ULL << (idx & 63U));
}

static inline boolean bitmap_test_bit(const uint64 *map, uint32 bit) {
    return ((map[bit >> 6] & (1ULL << (bit & 63U))) != 0ULL) ? TRUE : FALSE;
}

static inline void bitmap_set_bit(uint64 *map, uint32 bit) {
    map[bit >> 6] |= (1ULL << (bit & 63U));
}

static inline void bitmap_clear_bit(uint64 *map, uint32 bit) {
    map[bit >> 6] &= ~(1ULL << (bit & 63U));
}

/* 批量置位 [start, start + count)，调用方保证 count >= 1 且不越界 */
static inline void bitmap_set_range(uint64 *map, uint32 start, uint32 count) {
    uint32 end_incl = start + count - 1U;
    uint32 w_start  = start >> 6;
    uint32 b_start  = start & 63U;
    uint32 w_end    = end_incl >> 6;
    uint32 b_end    = end_incl & 63U;
    uint32 w;

    if (w_start == w_end) {
        uint64 mask = (~0ULL >> (63U - (b_end - b_start))) << b_start;
        map[w_start] |= mask;
        return;
    }

    map[w_start] |= (~0ULL << b_start);
    for (w = w_start + 1U; w < w_end; w++) {
        map[w] = ~0ULL;
    }
    map[w_end] |= (~0ULL >> (63U - b_end));
}

/* 批量清零 [start, start + count)，调用方保证 count >= 1 且不越界 */
static inline void bitmap_clear_range(uint64 *map, uint32 start, uint32 count) {
    uint32 end_incl = start + count - 1U;
    uint32 w_start  = start >> 6;
    uint32 b_start  = start & 63U;
    uint32 w_end    = end_incl >> 6;
    uint32 b_end    = end_incl & 63U;
    uint32 w;

    if (w_start == w_end) {
        uint64 mask = (~0ULL >> (63U - (b_end - b_start))) << b_start;
        map[w_start] &= ~mask;
        return;
    }

    map[w_start] &= ~(~0ULL << b_start);
    for (w = w_start + 1U; w < w_end; w++) {
        map[w] = 0ULL;
    }
    map[w_end] &= ~(~0ULL >> (63U - b_end));
}

extern pcpu_mgr_t g_pcpu;

/* 计算逻辑核 cpu_id 在 Per-CPU 窗口中 offset 偏移对应的全局规范虚拟地址 */
static inline uint64 pcpu_cpu_off_to_va(uint32 cpu_id, uint64 offset) {
    return vm_layout.percpu_vaddr_start + (((uint64)cpu_id) << PERCPU_WINDOW_SHIFT) + offset;
}

/* =========================================================================
 * 6. 内部跨文件原语（供 percpu_init.c 复用统一目录激活与页挂载引擎）
 * ========================================================================= */

boolean pcpu_activate_dir(uint32 dir_idx);
boolean pcpu_populate_range(uint32 dir_idx, uint32 pg_start, uint32 pg_end, boolean is_static);

/* =========================================================================
 * 7. 对外生命周期、动态分配与内存收缩接口
 * ========================================================================= */

boolean percpu_static_init(void);
void    alloc_percpu_setup_cpu_gs(uint32 cpu_id);

void   *alloc_percpu_align(uint64 size, uint64 align);
#define alloc_percpu(type) \
    ((type *)alloc_percpu_align((uint64)sizeof(type), (uint64)__alignof__(type)))

void    free_percpu(void *ptr);
uint32  alloc_percpu_reclaim(uint32 target_empty_pages);