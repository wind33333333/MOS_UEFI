#pragma once

/*
 * 单向依赖架构层与虚拟内存管理头文件：
 *   - ../x64/cpu.h : 提供基础类型（uint8/uint16/uint32/uint64/boolean）、
 *                    自旋锁、位运算汇编原语（asm_tzcnt/asm_lzcnt）及 %gs 寻址宏；
 *   - vmm.h        : 提供 kernel_space、vm_map_range / vm_unmap_range 及页表标志。
 */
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

/* 单次动态分配最大尺寸与最大对齐限制：32 KB（严格小于 256 KB 单目录跨度，杜绝跨目录拼接） */
#define PCPU_MAX_ALLOC_SIZE     (32U * 1024U)
#define PCPU_MAX_ALLOC_ALIGN    (32U * 1024U)

/*
 * 空页滞回缓冲水位（单核口径下的 4 KB 物理页数）：
 *   - PCPU_EMPTY_PAGES_LOW  : 滞回低水位（稳态保留目标）。触发回收后一次性回落至此值，
 *                             保留若干已映射空页供高频 alloc_percpu 零页表开销复用；
 *   - PCPU_EMPTY_PAGES_HIGH : 滞回高水位（回收触发阈值）。仅当全局缓冲空页数严格超过此值
 *                             才执行批量解除映射与全核 TLB Shootdown，避免在单一阈值抖动。
 */
#define PCPU_EMPTY_PAGES_LOW    4U
#define PCPU_EMPTY_PAGES_HIGH   16U

/* =========================================================================
 * 3. 两级双位图几何常量（256 KB 目录跨度，全面咬合 64 B 缓存行与 64 位字长）
 * ========================================================================= */

#define PCPU_PAGE_SHIFT          12U
#define PCPU_PAGE_SIZE           (1ULL << PCPU_PAGE_SHIFT)     /* 4 KB */

/* 每个一级目录项覆盖 256 KB Per-CPU 空间（包含 64 张 4 KB 页） */
#define PCPU_BMAP_SPAN_SHIFT     18U
#define PCPU_BMAP_SPAN_SIZE      (1U << PCPU_BMAP_SPAN_SHIFT)  /* 256 KB */
#define PCPU_BMAP_SPAN_MASK      (PCPU_BMAP_SPAN_SIZE - 1U)

/* 单目录对应 32768 个 8 B 单元：alloc_map 与 bound_map 各独占 1 张完整 4 KB (512 * 8 B) 页 */
#define PCPU_BMAP_BITS           (PCPU_BMAP_SPAN_SIZE >> PCPU_MIN_ALLOC_SHIFT) /* 32768 bit */
#define PCPU_BMAP_WORDS          (PCPU_BMAP_BITS >> 6)                         /* 512 个 uint64 */

/* 单张 4 KB 数据页对应 512 bit = 8 个 uint64 = 64 B（严格占满 1 条 CPU 缓存行） */
#define PCPU_BITS_PER_PAGE_SHIFT 9U
#define PCPU_BITS_PER_PAGE       (1U << PCPU_BITS_PER_PAGE_SHIFT)              /* 512 bit */
#define PCPU_PAGES_PER_DIR       (PCPU_BMAP_SPAN_SIZE >> PCPU_PAGE_SHIFT)      /* 64 页 */

/* 一级目录总数：128 MB / 256 KB = 512 项；全局摘要掩码占 8 个 uint64 = 64 B（1 条缓存行） */
#define PCPU_DIR_COUNT           ((uint32)(PERCPU_WINDOW_SIZE >> PCPU_BMAP_SPAN_SHIFT)) /* 512 */
#define PCPU_MASK_WORDS          (PCPU_DIR_COUNT >> 6)                                  /* 8 */

/* =========================================================================
 * 4. 核心数据结构定义
 * ========================================================================= */

/* 子系统生命周期状态机 */
typedef enum pcpu_state_e {
    PCPU_STATE_UNINIT = 0, /* 尚未初始化 */
    PCPU_STATE_EARLY  = 1, /* 阶段一完成：静态区映射、静态尾双位图挂载与 BSP %gs 就绪 */
    PCPU_STATE_READY  = 2  /* 阶段二完成：Buddy 已上线，动态分配、回收与滞回缓冲全面开放 */
} pcpu_state_e;

/*
 * 一级目录项（严格保持 32 字节，2 项精准填满 1 条 64 B 缓存行）：
 *   alloc_map     : 独立 4 KB 页（1=已占, 0=空闲），NULL 表示目录未激活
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

/* 运行时统计快照结构体 */
typedef struct pcpu_stats_t {
    uint32 nr_cpus;            /* 系统最大逻辑核数 */
    uint32 static_4k_pages;    /* 单核口径下静态区由 memblock 映射的 4 KB 页数 */
    uint32 active_dirs;        /* 当前持有双 4 KB 位图页的激活目录数 */
    uint32 populated_4k_pages; /* 单核口径下动态区由 Buddy 挂载的 4 KB 页总数（含滞回空页） */
    uint32 empty_4k_pages;     /* 单核口径下当前滞回缓冲中已挂载但全空的 4 KB 页数 */
    uint64 static_end_off;     /* 静态区结束偏移（即动态区可分配的最低字节偏移） */
    uint64 total_alloc_bytes;  /* 单核口径下当前活跃动态对象总字节数（8 B 向上对齐） */
} pcpu_stats_t;

/*
 * Per-CPU 分配器统一管理控制块（常驻核心 .bss，全子系统唯一全局实例 g_pcpu）：
 *   将滞回缓冲位图 empty_dir_mask / empty_maps 与 dirs[] 并行存放，既维持 dirs[] 每项
 *   严格 32 B 缓存行对齐，又支持回收路径按 64 B 摘要掩码快速定位含空页目录。
 */
typedef struct pcpu_mgr_t {
    /* 1. 核心窗口参数与并发控制（热读元数据集中在首条缓存行） */
    uint64           vaddr_base;                      /* Per-CPU 虚拟内存池总基址 */
    uint32           lock;                            /* 子系统并发自旋锁 */
    pcpu_state_e     state;                           /* 当前生命周期状态 */

    pcpu_stats_t     stats;                           /* 运行时统计信息 */

    /* 2. 目录级摘要位图（各独占 1 条 64 B 缓存行，支持 64 位字级快速检索） */
    uint64           avail_mask[PCPU_MASK_WORDS];     /* 已激活且有空闲槽位的目录 */
    uint64           uninit_mask[PCPU_MASK_WORDS];    /* 未激活的纯动态候选目录 */
    uint64           empty_dir_mask[PCPU_MASK_WORDS]; /* 持有滞回缓冲空页的目录 */

    /* 3. 每目录滞回空页位图（512 * 8 B = 4 KB；恒为 dirs[d].populated_map 的子集） */
    uint64           empty_maps[PCPU_DIR_COUNT];

    /* 4. 一级目录数组（512 * 32 B = 16 KB） */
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

/* 全子系统唯一的跨文件常驻全局管理实例（定义于 percpu.c 核心 .bss） */
extern pcpu_mgr_t g_pcpu;

/* 计算逻辑核 cpu_id 在 Per-CPU 窗口中 offset 偏移对应的全局规范虚拟地址 */
static inline uint64 pcpu_cpu_off_to_va(uint32 cpu_id, uint64 offset) {
    return g_pcpu.vaddr_base + (((uint64)cpu_id) << PERCPU_WINDOW_SHIFT) + offset;
}

/* =========================================================================
 * 6. 子系统生命周期、拓扑查询、动态分配与内存收缩接口
 * ========================================================================= */

/*
 * 阶段一初始化（memblock、ACPI 拓扑与内核页表 VMM 就绪后，Buddy 启动前调用）：
 *   vaddr_base     : Per-CPU 独立虚拟区域总基址（必须 4 KB 对齐，通常传 vm_layout.percpu_vaddr_start）
 *   template_vaddr : 静态 Per-CPU 初始模板高半区可读地址（无需拷贝初值可传 NULL）
 *   static_size    : 静态 Per-CPU 段总字节数（可为 0，此时自动预映射首张 4 KB 页并保留偏移 0 的 8 B 防护位）
 *   nr_cpus        : 系统最大可能逻辑核心数（nr_possible_cpus）
 * 说明：
 *   1. 全程采用纯 4 KB 页映射，为每颗核心按本地 NUMA 节点向 memblock 申请并映射静态页；
 *   2. 立即为静态尾部所在 256 KB 目录挂载双位图并标记静态占用，与运行期动态逻辑彻底统一。
 * 返回：TRUE 成功，FALSE 参数非法或早期内存不足。
 */
boolean alloc_percpu_early_init(uint64 vaddr_base,
                                const void *template_vaddr,
                                uint64 static_size,
                                uint32 nr_cpus);

/* 为指定逻辑 CPU 核心写入 IA32_GS_BASE（BSP 与每个 AP 上线时各自调用一次） */
void alloc_percpu_setup_cpu_gs(uint32 cpu_id);

/* 阶段二激活（Buddy 页分配器初始化完成后调用，开放动态 alloc_percpu / free_percpu） */
void alloc_percpu_dynamic_enable(void);

/* 只读查询接口：获取 Per-CPU 虚拟池总基址、逻辑核数与运行时统计快照 */
uint64 alloc_percpu_get_base(void);
uint32 alloc_percpu_get_nr_cpus(void);
void   alloc_percpu_get_stats(pcpu_stats_t *out_stats);

/*
 * 动态分配全核清零后的 Per-CPU 变量（返回相对 %gs 的非零偏移指针，失败返回 NULL）：
 *   size  : 请求字节数（1 .. PCPU_MAX_ALLOC_SIZE）
 *   align : 对齐字节数（0 表示默认 8 B；非 0 必须为 2 的幂且 <= PCPU_MAX_ALLOC_ALIGN）
 * 策略：单目录 256 KB 内低地址优先分配，优先复用滞回缓冲空页；目录不足时激活新目录从偏移 0 分配。
 * 约束：禁止在硬中断上下文调用（内部可能申请 Buddy 页及执行页表映射）。
 */
void *alloc_percpu_align(uint64 size, uint64 align);

/* 按类型自然对齐分配的便捷宏（__alignof__ 为 GCC 内建关键字，用法同 sizeof） */
#define alloc_percpu(type) \
    ((type *)alloc_percpu_align((uint64)sizeof(type), (uint64)__alignof__(type)))

/* 释放动态 Per-CPU 变量（带越界、未对齐、重复释放、对象内部野指针拦截，及空页滞回缓冲） */
void free_percpu(void *ptr);

/*
 * 主动收缩滞回缓冲空页（供内核内存压力回收器 / OOM 路径调用）：
 *   target_empty_pages : 回收后希望保留的空页数量（传 0 表示排空全部滞回空页）
 * 返回：本次实际解除映射并归还 Buddy 的单核口径 4 KB 页数。
 */
uint32 alloc_percpu_reclaim(uint32 target_empty_pages);