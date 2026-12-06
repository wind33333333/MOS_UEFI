#pragma once

#include "../x64/cpu.h"
#include "vmm.h"

/* =========================================================================
 * 1. 静态 Per-CPU 变量段属性修饰宏
 * ========================================================================= */

#define PERCPU_FIRST            __attribute__((section(".percpu_first")))
#define PERCPU                  __attribute__((section(".percpu")))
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

/* 空页滞回缓冲高低水位（单核口径 4 KB 页数） */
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

#define PCPU_BMAP_BITS           (PCPU_BMAP_SPAN_SIZE >> PCPU_MIN_ALLOC_SHIFT) /* 32768 bit */
#define PCPU_BMAP_WORDS          (PCPU_BMAP_BITS >> 6)                         /* 512 */

#define PCPU_BITS_PER_PAGE_SHIFT 9U
#define PCPU_BITS_PER_PAGE       (1U << PCPU_BITS_PER_PAGE_SHIFT)              /* 512 bit */
#define PCPU_PAGES_PER_DIR       (PCPU_BMAP_SPAN_SIZE >> PCPU_PAGE_SHIFT)      /* 64 页 */

#define PCPU_DIR_COUNT           ((uint32)(PERCPU_WINDOW_SIZE >> PCPU_BMAP_SPAN_SHIFT)) /* 512 */
#define PCPU_MASK_WORDS          (PCPU_DIR_COUNT >> 6)                                  /* 8 */

/* =========================================================================
 * 4. 核心数据结构定义
 * ========================================================================= */

typedef enum pcpu_state_e {
    PCPU_STATE_UNINIT = 0, /* 尚未初始化 */
    PCPU_STATE_EARLY  = 1, /* 阶段一完成：静态区挂载与 BSP %gs 就绪 */
    PCPU_STATE_READY  = 2  /* 阶段二完成：Buddy 已上线，动态分配、回收与滞回缓冲全面开放 */
} pcpu_state_e;

/* 一级目录项（40 字节内聚布局） */
typedef struct pcpu_dir_entry_t {
    uint64 *alloc_map;     /* 独立 4 KB 页（1=已占, 0=空闲），NULL 表示目录未激活 */
    uint64 *bound_map;     /* 独立 4 KB 页（1=对象末位），用于 free_percpu O(1) 还原长度 */
    uint64  populated_map; /* 64-bit 页挂载掩码：第 pg 位为 1 表示第 pg 页已全核挂载 */
    uint64  empty_map;     /* 64-bit 滞回空页掩码（恒为 populated_map 子集） */
    uint16  free_bits;     /* 当前空闲 8 B 单元数（0 .. 32768） */
    uint16  first_free;    /* 最低空闲位下标（全满为 32768） */
    uint16  high_water;    /* 精确高水位游标，支撑 O(1) Bump 快路径 */
    uint16  contig_hint;   /* 惰性最大连续空闲上界，用于快速剪枝 */
} pcpu_dir_entry_t;

typedef struct pcpu_stats_t {
    uint32 nr_cpus;            /* 系统最大逻辑核数 */
    uint32 static_4k_pages;    /* 单核口径下静态区挂载的 4 KB 页数 */
    uint32 active_dirs;        /* 当前持有双位图页的激活目录数 */
    uint32 populated_4k_pages; /* 单核口径下动态区挂载的 4 KB 页总数（含滞回空页） */
    uint32 empty_4k_pages;     /* 单核口径下当前滞回缓冲中的空页数 */
    uint64 static_end_off;     /* 静态区结束偏移（动态区最低可分配偏移） */
    uint64 total_alloc_bytes;  /* 单核口径下当前活跃动态对象总字节数 */
} pcpu_stats_t;

typedef struct pcpu_mgr_t {
    uint64           vaddr_base;
    uint32           lock;
    pcpu_state_e     state;
    pcpu_stats_t     stats;

    uint64           avail_mask[PCPU_MASK_WORDS];     /* 已激活且有空闲槽位的目录 */
    uint64           uninit_mask[PCPU_MASK_WORDS];    /* 未激活的纯动态候选目录 */
    uint64           empty_dir_mask[PCPU_MASK_WORDS]; /* 持有滞回缓冲空页的目录 */

    pcpu_dir_entry_t dirs[PCPU_DIR_COUNT];            /* 512 * 40 B = 20 KB */
} pcpu_mgr_t;

/* =========================================================================
 * 5. 跨文件共享的位图与地址换算内联原语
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

static inline uint64 pcpu_cpu_off_to_va(uint32 cpu_id, uint64 offset) {
    return g_pcpu.vaddr_base + (((uint64)cpu_id) << PERCPU_WINDOW_SHIFT) + offset;
}

/* =========================================================================
 * 6. 内部跨文件原语（供 percpu_init.c 复用统一目录激活与页挂载引擎）
 * ========================================================================= */

boolean pcpu_activate_dir(uint32 dir_idx);
boolean pcpu_populate_range(uint32 dir_idx, uint32 pg_start, uint32 pg_end, boolean is_static);

/* =========================================================================
 * 7. 对外生命周期、拓扑查询、动态分配与收缩接口
 * ========================================================================= */

boolean alloc_percpu_early_init(uint64 vaddr_base,
                                const void *template_vaddr,
                                uint64 static_size,
                                uint32 nr_cpus);
void    alloc_percpu_setup_cpu_gs(uint32 cpu_id);
void    alloc_percpu_dynamic_enable(void);

uint64  alloc_percpu_get_base(void);
uint32  alloc_percpu_get_nr_cpus(void);
void    alloc_percpu_get_stats(pcpu_stats_t *out_stats);

void   *alloc_percpu_align(uint64 size, uint64 align);
#define alloc_percpu(type) \
    ((type *)alloc_percpu_align((uint64)sizeof(type), (uint64)__alignof__(type)))

void    free_percpu(void *ptr);
uint32  alloc_percpu_reclaim(uint32 target_empty_pages);