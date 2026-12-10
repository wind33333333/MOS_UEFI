#pragma once

#include "../x64/cpu.h"
#include "vmm.h"

/* =========================================================================
 * 1. 静态 Per-CPU 变量段属性修饰宏
 *    编译器将带有这些属性的全局变量收集到独立的模板段（.percpu*），
 *    链接脚本按 .percpu_first -> .percpu -> .percpu_aligned 顺序拼接，
 *    引导阶段 percpu_static_init() 将模板段完整拷贝至每个 CPU 的私有窗口头部。
 * ========================================================================= */

/** 置顶静态变量：强制锁死在每核 Per-CPU 窗口偏移 0，专用于 cpu_control_block_t（含自引用指针） */
#define PERCPU_FIRST            __attribute__((section(".percpu_first")))

/** 常规静态 Per-CPU 变量：同时支持变量定义与 extern 声明 */
#define PERCPU                  __attribute__((section(".percpu")))

/** 指定字节对齐的静态 Per-CPU 变量：常用于 64 B 缓存行对齐以消除伪共享 */
#define PERCPU_ALIGNED(align)   __attribute__((section(".percpu_aligned"), aligned(align)))

/* =========================================================================
 * 2. 核心架构常量与空页滞回缓冲水位
 * ========================================================================= */

/** 单核固定 Per-CPU 虚拟窗口大小：128 MB (2^27 字节) */
#define PERCPU_WINDOW_SHIFT     27U
#define PERCPU_WINDOW_SIZE      (1ULL << PERCPU_WINDOW_SHIFT)

/** 最小分配粒度：8 字节（位图中 1 bit 代表 1 个 8 B 槽位，天然满足指针/uint64 对齐） */
#define PCPU_MIN_ALLOC_SHIFT    3U
#define PCPU_MIN_ALLOC_SIZE     (1U << PCPU_MIN_ALLOC_SHIFT)

/** 单次动态分配最大尺寸与最大对齐限制：均为 32 KB（严格小于 256 KB 单目录跨度，杜绝跨目录分配） */
#define PCPU_MAX_ALLOC_SIZE     (32U * 1024U)
#define PCPU_MAX_ALLOC_ALIGN    (32U * 1024U)

/**
 * 空页滞回缓冲高低水位（按单核口径统计 4 KB 页数）：
 *   - 释放导致空页数超过 HIGH (16) 时，按高地址优先批量回收物理页直至降至 LOW (4)；
 *   - 保留 [0, LOW] 的空页不立即解映射，吸收短生命周期对象的反复分配/释放抖动，减少 TLB 刷新。
 */
#define PCPU_EMPTY_PAGES_LOW    4U
#define PCPU_EMPTY_PAGES_HIGH   16U

/* =========================================================================
 * 3. 两级双位图几何常量（256 KB 目录跨度）
 * ========================================================================= */

/** 基础数据页大小：4 KB（Per-CPU 数据页强制 4 KB 粒度按需挂载与回收） */
#define PCPU_PAGE_SHIFT          12U
#define PCPU_PAGE_SIZE           (1ULL << PCPU_PAGE_SHIFT)

/** 单目录管理的虚拟地址跨度：256 KB (2^18 字节) */
#define PCPU_BMAP_SPAN_SHIFT     18U
#define PCPU_BMAP_SPAN_SIZE      (1U << PCPU_BMAP_SPAN_SHIFT)
#define PCPU_BMAP_SPAN_MASK      (PCPU_BMAP_SPAN_SIZE - 1U)

/**
 * 单目录位图几何：
 *   - 256 KB / 8 B = 32768 bit = 4096 B = 512 个 uint64；
 *   - alloc_map (4 KB) 与 bound_map (4 KB) 合并为单次 order-1 (8 KB) 连续物理页分配。
 */
#define PCPU_BMAP_BITS           (PCPU_BMAP_SPAN_SIZE >> PCPU_MIN_ALLOC_SHIFT) /* 32768 bit */
#define PCPU_BMAP_WORDS          (PCPU_BMAP_BITS >> 6)                         /* 512 个 uint64 */

/**
 * 单张 4 KB 数据页与位图的对应关系：
 *   - 4 KB / 8 B = 512 bit = 8 个 uint64 = 64 字节，恰好精确占满 1 条 x86-64 缓存行；
 *   - 单目录涵盖 256 KB / 4 KB = 64 页，恰好用 1 个 uint64（populated_map / empty_map）完整表示。
 */
#define PCPU_BITS_PER_PAGE_SHIFT 9U
#define PCPU_BITS_PER_PAGE       (1U << PCPU_BITS_PER_PAGE_SHIFT)              /* 512 bit */
#define PCPU_PAGES_PER_DIR       (PCPU_BMAP_SPAN_SIZE >> PCPU_PAGE_SHIFT)      /* 64 页 */

/** 一级目录总项数：128 MB / 256 KB = 512 项 */
#define PCPU_DIR_COUNT           ((uint32)(PERCPU_WINDOW_SIZE >> PCPU_BMAP_SPAN_SHIFT)) /* 512 */

/**
 * 静态 Per-CPU 段原始字节数与 8 B 向上对齐后的结束偏移：
 *   - 若静态段为空（PCPU_STATIC_SIZE == 0），强行保留偏移 0 的 8 B 防护位，
 *     防止动态分配返回偏移 0（即 NULL），与分配失败返回值冲突。
 */
#define PCPU_STATIC_SIZE ((uint64)_end_percpu_static - (uint64)_start_percpu_static)
#define PCPU_STATIC_END_OFF \
        ((PCPU_STATIC_SIZE == 0ULL) \
        ? (uint64)PCPU_MIN_ALLOC_SIZE \
        : ((PCPU_STATIC_SIZE + (uint64)PCPU_MIN_ALLOC_SIZE - 1ULL) & \
        ~((uint64)PCPU_MIN_ALLOC_SIZE - 1ULL)))

/* =========================================================================
 * 4. 核心数据结构定义（极致精简，零多余掩码，全缓存行对齐）
 * ========================================================================= */

/**
 * @brief 一级目录项（严格 32 字节，2 项精准填满 1 条 64 B 缓存行）
 *
 * 每个目录项管理每核窗口内连续 256 KB（64 张 4 KB 页）的同步分配状态：
 *   - bmap          : 指向连续 8 KB (order-1) 位图页虚拟地址；
 *                     前 512 个 uint64 为 alloc_map（占用态），后 512 个为 bound_map（对象尾边界）；
 *                     NULL 表示目录尚未激活、已回收卸载，或为被静态区 100% 占满的前置目录。
 *   - populated_map : 64-bit 物理页挂载掩码，bit[pg] == 1 表示第 pg 张 4 KB 页已全核映射。
 *   - empty_map     : 64-bit 滞回空页掩码（恒为 populated_map 子集），bit[pg] == 1 表示已映射且全空。
 *   - free_bits     : 目录内当前剩余空闲 8 B 槽位数（0 .. 32768）。
 *   - first_free    : 最低空闲位下标（全满时为 32768），用于跳过低地址已满前缀。
 *   - high_water    : 精确高水位游标，[high_water, 32768) 区间恒为空；
 *                     当 first_free == high_water 时说明下方无空洞，触发 O(1) Bump 极速分配。
 *   - contig_hint   : 惰性最大连续空闲长度上界（永不低估），分配扫描时用于零访存剪枝跳过碎片目录。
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

/** 从目录项提取占用位图 alloc_map 基址（前 4 KB） */
#define PCPU_ALLOC_MAP(dir)  ((dir)->bmap)

/** 从目录项提取对象结束边界位图 bound_map 基址（后 4 KB） */
#define PCPU_BOUND_MAP(dir)  ((dir)->bmap + PCPU_BMAP_WORDS)

/**
 * @brief Per-CPU 分配器全局管理控制块（唯一实例 g_pcpu，常驻核心 .bss）
 *
 * 缓存行布局：
 *   - 缓存行 0    : 12 字节热控制元数据（lock / empty_4k_pages / max_active_dir）；
 *   - 缓存行 1 起 : 512 * 32 B = 16 KB 一级目录数组，强制 64 B 对齐，避免单个目录项跨缓存行分裂。
 */
typedef struct pcpu_mgr_t {
    uint32           lock;           /* 子系统全局并发自旋锁 */
    uint32           empty_4k_pages; /* 单核口径下全系统滞回缓冲中的 4 KB 空页总数 */
    uint32           max_active_dir; /* 当前已激活目录的最大下标 + 1，用于收紧扫描与回收边界 */

    pcpu_dir_entry_t dirs[PCPU_DIR_COUNT] __attribute__((aligned(64)));
} pcpu_mgr_t;

/* =========================================================================
 * 5. 跨文件共享的基础位图与地址换算内联原语
 * ========================================================================= */

/**
 * @brief 检测位图中第 bit 位是否为 1
 * @param map 位图基址
 * @param bit 目标位下标
 * @return boolean 为 1 返回 TRUE，为 0 返回 FALSE
 */
static inline boolean bitmap_test_bit(const uint64 *map, uint32 bit) {
    return ((map[bit >> 6] & (1ULL << (bit & 63U))) != 0ULL) ? TRUE : FALSE;
}

/**
 * @brief 将位图中第 bit 位置 1
 * @param map 位图基址
 * @param bit 目标位下标
 */
static inline void bitmap_set_bit(uint64 *map, uint32 bit) {
    map[bit >> 6] |= (1ULL << (bit & 63U));
}

/**
 * @brief 将位图中第 bit 位清 0
 * @param map 位图基址
 * @param bit 目标位下标
 */
static inline void bitmap_clear_bit(uint64 *map, uint32 bit) {
    map[bit >> 6] &= ~(1ULL << (bit & 63U));
}

/**
 * @brief 批量将位图区间 [start, start + count) 置 1（按 64 位字整字写入，杜绝未定义移位）
 *
 * 调用方须保证 count >= 1 且区间不越界。
 *
 * @param map   位图基址
 * @param start 起始位下标（包含）
 * @param count 置位总位数（>= 1）
 */
static inline void bitmap_set_range(uint64 *map, uint32 start, uint32 count) {
    uint32 end_incl = start + count - 1U; /* 闭区间末尾位下标 */
    uint32 w_start  = start >> 6;         /* 起始位所在 64 位字下标 */
    uint32 b_start  = start & 63U;        /* 起始位字内偏移 (0..63) */
    uint32 w_end    = end_incl >> 6;      /* 结束位所在 64 位字下标 */
    uint32 b_end    = end_incl & 63U;     /* 结束位字内偏移 (0..63) */
    uint32 w;

    /* 情形 1：起止位落在同一个 uint64 字内，一次掩码置位完成 */
    if (w_start == w_end) {
        /* (~0ULL >> (63 - len + 1)) 生成低位连续 1 掩码，再左移至 b_start 对齐 */
        uint64 mask = (~0ULL >> (63U - (b_end - b_start))) << b_start;
        map[w_start] |= mask;
        return;
    }

    /* 情形 2：跨多个 uint64 字：首字高段置 1 -> 中间整字填 ~0ULL -> 尾字低段置 1 */
    map[w_start] |= (~0ULL << b_start);
    for (w = w_start + 1U; w < w_end; w++) {
        map[w] = ~0ULL;
    }
    map[w_end] |= (~0ULL >> (63U - b_end));
}

/**
 * @brief 批量将位图区间 [start, start + count) 清 0（按 64 位字整字清除，杜绝未定义移位）
 *
 * 调用方须保证 count >= 1 且区间不越界。
 *
 * @param map   位图基址
 * @param start 起始位下标（包含）
 * @param count 清零总位数（>= 1）
 */
static inline void bitmap_clear_range(uint64 *map, uint32 start, uint32 count) {
    uint32 end_incl = start + count - 1U; /* 闭区间末尾位下标 */
    uint32 w_start  = start >> 6;         /* 起始位所在 64 位字下标 */
    uint32 b_start  = start & 63U;        /* 起始位字内偏移 (0..63) */
    uint32 w_end    = end_incl >> 6;      /* 结束位所在 64 位字下标 */
    uint32 b_end    = end_incl & 63U;     /* 结束位字内偏移 (0..63) */
    uint32 w;

    /* 情形 1：起止位落在同一个 uint64 字内，一次反掩码清零完成 */
    if (w_start == w_end) {
        uint64 mask = (~0ULL >> (63U - (b_end - b_start))) << b_start;
        map[w_start] &= ~mask;
        return;
    }

    /* 情形 2：跨多个 uint64 字：首字高段清 0 -> 中间整字清 0 -> 尾字低段清 0 */
    map[w_start] &= ~(~0ULL << b_start);
    for (w = w_start + 1U; w < w_end; w++) {
        map[w] = 0ULL;
    }
    map[w_end] &= ~(~0ULL >> (63U - b_end));
}

/** 全局唯一 Per-CPU 管理控制块声明（定义于 percpu.c） */
extern pcpu_mgr_t g_pcpu;

/**
 * @brief 计算指定逻辑 CPU 在 Per-CPU 窗口内某偏移对应的全局规范虚拟地址
 *
 * 地址布局：percpu_vaddr_start + cpu_id * 128 MB + offset
 *
 * @param cpu_id 目标逻辑 CPU 编号
 * @param offset Per-CPU 窗口内字节偏移（0 .. PERCPU_WINDOW_SIZE - 1）
 * @return uint64 全局规范内核虚拟地址
 */
static inline uint64 pcpu_cpu_off_to_va(uint32 cpu_id, uint64 offset) {
    return vm_layout.percpu_vaddr_start + (((uint64)cpu_id) << PERCPU_WINDOW_SHIFT) + offset;
}

/* =========================================================================
 * 6. 内部跨文件原语（供 percpu_init.c 复用统一目录激活与页挂载引擎）
 * ========================================================================= */

/** 为指定目录分配并初始化 order-1 (8 KB) 双位图页，更新 max_active_dir */
boolean pcpu_activate_dir(uint32 dir_idx);

/** 按需为指定目录的 [pg_start, pg_end] 闭区间页执行全核 NUMA 物理页分配与映射 */
boolean pcpu_populate_range(uint32 dir_idx, uint32 pg_start, uint32 pg_end);

/* =========================================================================
 * 7. 对外生命周期、动态分配与内存收缩接口
 * ========================================================================= */

/** 引导期静态 Per-CPU 区初始化：挂载静态页、锁定尾目录静态位、拷贝初值并配置 BSP %gs */
boolean percpu_static_init(void);

/** 为指定逻辑 CPU 核心写入 IA32_GS_BASE（供 AP 上线或热插拔阶段调用） */
void    alloc_percpu_setup_cpu_gs(uint32 cpu_id);

/** 动态分配指定尺寸与对齐要求的 Per-CPU 对象，返回窗口内偏移（强转为指针，失败返回 NULL） */
void   *alloc_percpu_align(uint64 size, uint64 align);

/** 按类型自动推导尺寸与自然对齐的便捷分配宏 */
#define alloc_percpu(type) \
    ((type *)alloc_percpu_align((uint64)sizeof(type), (uint64)__alignof__(type)))

/** 释放由 alloc_percpu / alloc_percpu_align 分配的 Per-CPU 对象（内置越界/重复释放/野指针检测） */
void    free_percpu(void *ptr);

/** 主动触发空页滞回缓冲收缩，将全系统缓冲空页数降至 target_empty_pages，返回实际回收页数 */
uint32  alloc_percpu_reclaim(uint32 target_empty_pages);