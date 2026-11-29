#pragma once

#include "alloc_percpu.h"

/* =========================================================================
 * 1. 两级懒加载双位图几何常量（256 KB 目录跨度，全面咬合 64 B 缓存行与 64 位寄存器）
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
#define PCPU_WORDS_PER_PAGE      (PCPU_BITS_PER_PAGE >> 6)                     /* 8 words */
#define PCPU_PAGES_PER_DIR       (PCPU_BMAP_SPAN_SIZE >> PCPU_PAGE_SHIFT)      /* 64 页 */

/* 一级目录总数：128 MB / 256 KB = 512 项；全局掩码占 8 个 uint64 = 严格 64 B（1 条缓存行） */
#define PCPU_DIR_COUNT           ((uint32)(PERCPU_WINDOW_SIZE >> PCPU_BMAP_SPAN_SHIFT)) /* 512 */
#define PCPU_MASK_WORDS          (PCPU_DIR_COUNT >> 6)                                  /* 8 */

/*
 * 一级目录项（严格 32 字节，512 项共 16 KB 常驻核心 .bss，2 项精准填满 1 条 64 B 缓存行）：
 *   alloc_map     : 独立 4 KB order-0 页（1=已占, 0=空闲），NULL 表示该目录未激活
 *   bound_map     : 独立 4 KB order-0 页（1=对象末位, 0=非末位），用于 free_percpu O(1) 算长度
 *   populated_map : 64-bit 掩码，第 pg 位为 1 表示该目录内第 pg 张 4 KB 页已全核挂载物理页
 *   free_bits     : 目录内当前空闲 8 B 单元数（0 .. 32768，完整落入 uint16）
 *   first_free    : 首个空闲位下标（无空位时为 32768）
 *   high_water    : 高水位游标，[high_water, 32768) 区间恒为空，支撑 O(1) Bump 分配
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

/* 纯 C 编译期尺寸断言（不依赖 C11 _Static_assert） */
typedef char pcpu_chk_dir_entry_32b[(sizeof(pcpu_dir_entry_t) == 32) ? 1 : -1];
typedef char pcpu_chk_bmap_4kb[(PCPU_BMAP_WORDS * sizeof(uint64) == 4096) ? 1 : -1];
typedef char pcpu_chk_pages_64[(PCPU_PAGES_PER_DIR == 64) ? 1 : -1];
typedef char pcpu_chk_dir_512[(PCPU_DIR_COUNT == 512) ? 1 : -1];

/* =========================================================================
 * 2. 跨文件共享的常驻全局状态（全部定义在 alloc_percpu.c，不被 .init_* 丢弃）
 * ========================================================================= */

extern pcpu_dir_entry_t g_pcpu_dir[PCPU_DIR_COUNT];
extern uint64           g_pcpu_avail_mask[PCPU_MASK_WORDS];  /* 已激活且有空闲位的目录掩码 */
extern uint64           g_pcpu_uninit_mask[PCPU_MASK_WORDS]; /* 未激活（位图页为 NULL）的动态目录掩码 */

/*
 * 静态区与动态区衔接边界（实现静态尾部零浪费复用）：
 *   g_pcpu_static_end_off   : 静态区严格结束偏移（8 B 对齐，恒 >= 8 防止动态返回 NULL）
 *   g_pcpu_first_dyn_dir    : 动态区可搜索的起始目录号（即静态尾所在目录 g_pcpu_tail_dir）
 *   g_pcpu_tail_dir         : 静态区尾部所在的目录号
 *   g_pcpu_tail_static_bits : g_pcpu_tail_dir 内被静态区永久占用的前置 8 B 单元数（0 .. 32767）
 *                             若为 0 表示静态区恰好对齐到 256 KB 边界，无混合目录
 */
extern uint64           g_pcpu_static_end_off;
extern uint32           g_pcpu_first_dyn_dir;
extern uint32           g_pcpu_tail_dir;
extern uint32           g_pcpu_tail_static_bits;

extern boolean          g_pcpu_early_ready;
extern boolean          g_pcpu_dyn_ready;

/* 运行时统计计数器（由锁保护更新） */
extern uint32           g_pcpu_stat_static_4k_pages;
extern uint32           g_pcpu_stat_active_dirs;
extern uint32           g_pcpu_stat_pop_4k_pages;
extern uint64           g_pcpu_stat_alloc_bytes;

/* =========================================================================
 * 3. 基础位操作与内存辅助内联函数
 * ========================================================================= */

static inline uint64 pcpu_align_up_u64(uint64 val, uint64 align) {
    return (val + align - 1ULL) & (~(align - 1ULL));
}

/* 统计非零 64 位无符号整数最低位连续 0 的个数（uint64 即 unsigned long long） */
static inline uint32 pcpu_ctz64(uint64 x) {
    return (uint32)__builtin_ctzll(x);
}

static inline void pcpu_mask_set(uint64 *mask, uint32 idx) {
    mask[idx >> 6] |= (1ULL << (idx & 63U));
}

static inline void pcpu_mask_clear(uint64 *mask, uint32 idx) {
    mask[idx >> 6] &= ~(1ULL << (idx & 63U));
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
    return g_pcpu_vaddr_base + (((uint64)cpu_id) << PERCPU_WINDOW_SHIFT) + offset;
}

