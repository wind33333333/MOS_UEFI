#pragma once

#include "alloc_percpu.h"

/* =========================================================================
 * 1. 两级双位图几何常量（256 KB 目录跨度，全面咬合 64 B 缓存行与 64 位寄存器）
 * ========================================================================= */

#define PCPU_PAGE_SHIFT          12U
#define PCPU_PAGE_SIZE           (1ULL << PCPU_PAGE_SHIFT)     /* 4 KB */

/* 每个一级目录项覆盖 256 KB Per-CPU 空间（含 64 张 4 KB 页） */
#define PCPU_BMAP_SPAN_SHIFT     18U
#define PCPU_BMAP_SPAN_SIZE      (1U << PCPU_BMAP_SPAN_SHIFT)  /* 256 KB */
#define PCPU_BMAP_SPAN_MASK      (PCPU_BMAP_SPAN_SIZE - 1U)

/* 单目录对应 32768 个 8 B 单元：alloc_map 与 bound_map 各独占 1 张完整 4 KB (512 * 8 B) 页 */
#define PCPU_BMAP_BITS           (PCPU_BMAP_SPAN_SIZE >> PCPU_MIN_ALLOC_SHIFT) /* 32768 bit */
#define PCPU_BMAP_WORDS          (PCPU_BMAP_BITS >> 6)                         /* 512 个 uint64 */

/* 单张 4 KB 数据页对应 512 bit = 8 个 uint64 = 64 B（严格 1 条 CPU 缓存行） */
#define PCPU_BITS_PER_PAGE_SHIFT 9U
#define PCPU_BITS_PER_PAGE       (1U << PCPU_BITS_PER_PAGE_SHIFT)              /* 512 bit */
#define PCPU_PAGES_PER_DIR       (PCPU_BMAP_SPAN_SIZE >> PCPU_PAGE_SHIFT)      /* 64 页 */

/* 一级目录总数：128 MB / 256 KB = 512 项；全局摘要掩码占 8 个 uint64 = 64 B（1 条缓存行） */
#define PCPU_DIR_COUNT           ((uint32)(PERCPU_WINDOW_SIZE >> PCPU_BMAP_SPAN_SHIFT)) /* 512 */
#define PCPU_MASK_WORDS          (PCPU_DIR_COUNT >> 6)                                  /* 8 */

/* 子系统生命周期状态机（替代原先分散的 early_ready / dyn_ready 两个布尔变量） */
typedef enum pcpu_state_e {
    PCPU_STATE_UNINIT = 0, /* 尚未初始化 */
    PCPU_STATE_EARLY  = 1, /* 阶段一完成：静态区映射、静态尾双位图挂载与每核 %gs 就绪 */
    PCPU_STATE_READY  = 2  /* 阶段二完成：Buddy 已上线，动态分配与回收全面开放 */
} pcpu_state_e;

/*
 * 一级目录项（严格 32 字节，2 项精准填满 1 条 64 B 缓存行）：
 *   alloc_map     : 独立 4 KB 页（1=已占, 0=空闲），NULL 表示目录未激活或被静态区 100% 占满
 *   bound_map     : 独立 4 KB 页（1=对象末位, 0=非末位），用于 free_percpu O(1) 还原对象长度
 *   populated_map : 64-bit 页挂载掩码，第 pg 位为 1 表示第 pg 张 4 KB 页已全核挂载物理页
 *   free_bits     : 目录内当前空闲 8 B 单元数（0 .. 32768，完整落入 uint16）
 *   first_free    : 最低空闲位下标（全满时为 32768）
 *   high_water    : 精确高水位游标，[high_water, 32768) 区间恒为空，支撑 O(1) Bump 分配
 *   contig_hint   : 惰性最大连续空闲上界（永不低估，用于零访存剪枝跳过碎片目录）
 */
typedef struct pcpu_dir_entry_t {
    uint64 *alloc_map;
    uint64 *bound_map;
    uint64  populated_map;
    uint16  free_bits;
    uint16  first_free;
    uint16  high_water;
    uint16  contig_hint;
} pcpu_dir_entry_t;

/*
 * Per-CPU 分配器统一管理控制块（常驻核心 .bss，全子系统唯一全局实例 g_pcpu）：
 * 精简剔除了原先的 first_dyn_dir / tail_dir / tail_static_bits 等静态尾特判变量。
 */
typedef struct pcpu_mgr_t {
    /* 1. 核心窗口参数与并发控制（热读元数据集中在首条缓存行） */
    uint64           vaddr_base;                   /* Per-CPU 虚拟内存池总基址 */
    uint64           static_end_off;               /* 静态区结束偏移（8 B 对齐，恒 >= 8，拦截误释放静态区） */
    uint32           nr_cpus;                      /* 纳入管理的逻辑 CPU 总数 */
    uint32           lock;                         /* 子系统并发自旋锁 */
    uint8            state;                        /* 当前生命周期状态（pcpu_state_e） */
    uint8            _pad[3];

    /* 2. 运行时统计计数器（均按单核视角计量，总物理占用需乘以 nr_cpus） */
    uint32           stat_static_4k_pages;         /* 早期阶段为静态模板预映射的 4 KB 页数 */
    uint32           stat_active_dirs;             /* 当前持有双 4 KB 位图页的激活目录数 */
    uint32           stat_pop_4k_pages;            /* 动态阶段按需提交映射的 4 KB 数据页数 */
    uint64           stat_alloc_bytes;             /* 当前活跃动态对象有效字节数（8 B 对齐） */

    /* 3. 目录级摘要位图（各独占 1 条 64 B 缓存行，支持字级快速检索） */
    uint64           avail_mask[PCPU_MASK_WORDS]   __attribute__((aligned(64))); /* 已激活且有空闲槽位的目录 */
    uint64           uninit_mask[PCPU_MASK_WORDS]  __attribute__((aligned(64))); /* 未激活的纯动态候选目录 */

    /* 4. 一级目录数组（512 * 32 B = 16 KB） */
    pcpu_dir_entry_t dirs[PCPU_DIR_COUNT]          __attribute__((aligned(64)));
} pcpu_mgr_t;

/* 纯 C 编译期尺寸与几何断言 */
typedef char pcpu_chk_dir_entry_32b[(sizeof(pcpu_dir_entry_t) == 32) ? 1 : -1];
typedef char pcpu_chk_bmap_4kb[(PCPU_BMAP_WORDS * sizeof(uint64) == 4096) ? 1 : -1];
typedef char pcpu_chk_pages_64[(PCPU_PAGES_PER_DIR == 64) ? 1 : -1];
typedef char pcpu_chk_dir_512[(PCPU_DIR_COUNT == 512) ? 1 : -1];
typedef char pcpu_chk_span_ge_max[(PCPU_BMAP_SPAN_SIZE >= PCPU_MAX_ALLOC_SIZE) ? 1 : -1];

/* 全子系统唯一的跨文件常驻全局管理实例（定义于 alloc_percpu.c 核心 .bss） */
extern pcpu_mgr_t g_pcpu;

/* =========================================================================
 * 2. 跨文件共享的基础位图与内存辅助内联原语
 * ========================================================================= */

static inline uint64 pcpu_align_up_u64(uint64 val, uint64 align) {
    return (val + align - 1ULL) & (~(align - 1ULL));
}

static inline uint32 pcpu_ctz64(uint64 x) {
    return (uint32)__builtin_ctzll(x);
}

static inline uint32 pcpu_clz64(uint64 x) {
    return (uint32)__builtin_clzll(x);
}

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

/* 批量置位 [start, start + count)，调用方保证 count >= 1 */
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

/* 批量清零 [start, start + count)，调用方保证 count >= 1 */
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

static inline void pcpu_memzero(void *dst, uint64 len) {
    uint8 *p = (uint8 *)dst;
    while (len >= 8ULL) {
        *(uint64 *)p = 0ULL;
        p += 8ULL;
        len -= 8ULL;
    }
    while (len > 0ULL) {
        *p++ = 0U;
        len--;
    }
}

static inline void pcpu_memcpy(void *dst, const void *src, uint64 len) {
    uint8 *d = (uint8 *)dst;
    const uint8 *s = (const uint8 *)src;
    while (len >= 8ULL) {
        *(uint64 *)d = *(const uint64 *)s;
        d += 8ULL;
        s += 8ULL;
        len -= 8ULL;
    }
    while (len > 0ULL) {
        *d++ = *s++;
        len--;
    }
}

/* 计算逻辑核 cpu_id 在 Per-CPU 窗口中 offset 偏移对应的全局规范虚拟地址 */
static inline uint64 pcpu_cpu_off_to_va(uint32 cpu_id, uint64 offset) {
    return g_pcpu.vaddr_base + (((uint64)cpu_id) << PERCPU_WINDOW_SHIFT) + offset;
}