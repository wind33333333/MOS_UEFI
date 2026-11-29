#include "alloc_percpu_internal.h"
#include "pmm.h"
#include "vmm.h"
#include "tlb.h"
#include "printk.h"
#include "../x64/numa_node.h"

extern vm_space_t kernel_space;

/* 批量回收空页时的栈上暂存物理页帧容量（512 B 栈空间，零堆依赖，大幅减少跨核 IPI 次数） */
#define PCPU_RECLAIM_BATCH_MAX  64U

/* =========================================================================
 * 0. 运行期常驻全局状态（位于内核核心 .bss，绝不被 Kernel.lds 的 *init.o 丢弃）
 * ========================================================================= */
/* ========================================================================= */
/* 1. 全局窗口基址与核心拓扑参数                                             */
/* ========================================================================= */

/* Per-CPU 虚拟内存池总基址（CPU i 的 128 MB 独立窗口起始于 base + i * 128 MB） */
uint64           g_pcpu_vaddr_base = 0ULL;

/* 纳入 Per-CPU 管理的逻辑 CPU 总数（决定每次动态扩页需跨多少颗核同步映射） */
uint32           g_pcpu_nr_cpus    = 0U;

/* ========================================================================= */
/* 2. 两级目录表与摘要位图（所有 CPU 共享同一套偏移分配视图）                */
/* ========================================================================= */

/* 一级目录数组：512 项 * 32 B = 16 KB，每项管辖 256 KB（共覆盖单核 128 MB 窗口） */
pcpu_dir_entry_t g_pcpu_dir[PCPU_DIR_COUNT];

/* 已激活且仍有空闲槽位的目录摘要位图（512 bit = 64 B，独占 1 条缓存行加速检索） */
uint64           g_pcpu_avail_mask[PCPU_MASK_WORDS];

/* 尚未激活（双位图页未分配，处于零内存占用状态）的候选目录摘要位图（64 B） */
uint64           g_pcpu_uninit_mask[PCPU_MASK_WORDS];

/* ========================================================================= */
/* 3. 静/动态区域分界与尾部混合目录控制状态                                  */
/* ========================================================================= */

/* 静态 Per-CPU 模板区结束偏移（按 8 B 向上对齐，最小保留 8 B 作偏移 0 的 NULL 防护） */
uint64           g_pcpu_static_end_off   = (uint64)PCPU_MIN_ALLOC_SIZE;

/* 动态分配允许扫描的起始目录号（与 g_pcpu_tail_dir 对齐，跳过纯静态占满的前置目录） */
uint32           g_pcpu_first_dyn_dir    = 0U;

/* 静态区末尾所在的边界目录号（若 tail_static_bits > 0，则为静/动态共用混合目录） */
uint32           g_pcpu_tail_dir         = 0U;

/* 边界目录头部被静态区永久锁死的 8 B 单元数（首次激活该目录时据此初始化位图） */
uint32           g_pcpu_tail_static_bits = 0U;

/* ========================================================================= */
/* 4. 子系统两阶段初始化就绪标志                                             */
/* ========================================================================= */

/* 阶段一就绪标志：早期 memblock 静态模板映射及每核 %gs 基址配置已完成 */
boolean          g_pcpu_early_ready = FALSE;

/* 阶段二就绪标志：Buddy 物理页分配器已上线，允许动态申请位图页与扩充 4 KB 数据页 */
boolean          g_pcpu_dyn_ready   = FALSE;

/* ========================================================================= */
/* 5. 运行时资源统计计数器（均按单核视角计量，总物理页占用需乘以 nr_cpus）   */
/* ========================================================================= */

/* 早期启动阶段为静态模板预映射的 4 KB 物理页数（单核计数，全生命周期不可释放） */
uint32           g_pcpu_stat_static_4k_pages = 0U;

/* 当前处于激活状态的动态目录数（每个激活目录全局占用 2 张 4 KB 位图页） */
uint32           g_pcpu_stat_active_dirs     = 0U;

/* 动态分配阶段按需提交映射的 4 KB 数据页数（单核计数，不含静态页与目录位图页） */
uint32           g_pcpu_stat_pop_4k_pages    = 0U;

/* 当前已分配出的动态 Per-CPU 有效负载字节数（单核计数，按 8 B 对齐粒度累计） */
uint64           g_pcpu_stat_alloc_bytes     = 0ULL;

/* 为当前 CPU 核心写入 IA32_GS_BASE（常驻 .text，兼容后续 AP 热插拔唤醒） */
void alloc_percpu_setup_cpu_gs(uint32 cpu_id) {
    if (!g_pcpu_early_ready || cpu_id >= g_pcpu_nr_cpus) {
        return;
    }

    uint64 gs_base = pcpu_cpu_off_to_va(cpu_id, 0ULL);
    uint32 lo = (uint32)(gs_base & 0xFFFFFFFFULL);
    uint32 hi = (uint32)(gs_base >> 32);

    __asm__ __volatile__("wrmsr" :: "c"(GS_BASE_MSR), "a"(lo), "d"(hi) : "memory");
}

/* =========================================================================
 * 1. 基础位图操作原语（字级跳过优化，杜绝 64 位移位未定义行为）
 * ========================================================================= */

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
static void bitmap_set_range(uint64 *map, uint32 start, uint32 count) {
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
static void bitmap_clear_range(uint64 *map, uint32 start, uint32 count) {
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

/* 在 [start, total_bits) 内查找下一个值为 0 的位，未找到返回 total_bits */
static uint32 bitmap_find_next_zero(const uint64 *map, uint32 total_bits, uint32 start) {
    if (start >= total_bits) {
        return total_bits;
    }
    uint32 w           = start >> 6;
    uint32 bit         = start & 63U;
    uint32 total_words = (total_bits + 63U) >> 6;
    uint64 inv         = (~map[w]) & (~0ULL << bit);

    while (inv == 0ULL) {
        w++;
        if (w >= total_words) {
            return total_bits;
        }
        inv = ~map[w];
    }

    uint32 res = (w << 6) + pcpu_ctz64(inv);
    return (res < total_bits) ? res : total_bits;
}

/* 在 [start, total_bits) 内查找下一个值为 1 的位，未找到返回 total_bits */
static uint32 bitmap_find_next_one(const uint64 *map, uint32 total_bits, uint32 start) {
    if (start >= total_bits) {
        return total_bits;
    }
    uint32 w           = start >> 6;
    uint32 bit         = start & 63U;
    uint32 total_words = (total_bits + 63U) >> 6;
    uint64 val         = map[w] & (~0ULL << bit);

    while (val == 0ULL) {
        w++;
        if (w >= total_words) {
            return total_bits;
        }
        val = map[w];
    }

    uint32 res = (w << 6) + pcpu_ctz64(val);
    return (res < total_bits) ? res : total_bits;
}

/* 在 512 位目录掩码 [start, end) 内查找下一个置 1 的目录号，未找到返回 end */
static uint32 mask_find_next_one_range(const uint64 *mask, uint32 start, uint32 end) {
    if (start >= end) {
        return end;
    }
    uint32 w      = start >> 6;
    uint32 bit    = start & 63U;
    uint32 last_w = (end - 1U) >> 6;
    uint64 val    = mask[w] & (~0ULL << bit);

    while (val == 0ULL) {
        w++;
        if (w > last_w) {
            return end;
        }
        val = mask[w];
    }

    uint32 res = (w << 6) + pcpu_ctz64(val);
    return (res < end) ? res : end;
}

/*
 * 单缓存行（64 B = 8 个 uint64）无分支判空：
 * 检查目录内第 pg 张 4 KB 数据页对应的 512 bit 是否全部为 0。
 * 注：凡含静态区前置保留位的页面，其对应位恒为 1，此处必定返回 FALSE，绝不会误回收 memblock 静态页。
 */
static inline boolean pcpu_page_is_empty(const uint64 *alloc_map, uint32 pg) {
    uint32 base = pg << 3;
    uint64 acc  = alloc_map[base + 0U] | alloc_map[base + 1U] |
                  alloc_map[base + 2U] | alloc_map[base + 3U] |
                  alloc_map[base + 4U] | alloc_map[base + 5U] |
                  alloc_map[base + 6U] | alloc_map[base + 7U];
    return (acc == 0ULL) ? TRUE : FALSE;
}

/* =========================================================================
 * 2. 二级双位图页懒加载激活与释放（独立 2 张 4 KB order-0 页，全走 PCP 快路径）
 * ========================================================================= */

static boolean pcpu_activate_dir(uint32 dir_idx) {
    pcpu_dir_entry_t *dir = &g_pcpu_dir[dir_idx];

    /* 申请第 1 张 4 KB order-0 页：独立存放 alloc_map (32768 bit) */
    uint64 alloc_phys = pcpu_arch_buddy_alloc_page_node(THIS_CCB->numa_node);
    if (alloc_phys == 0ULL) {
        return FALSE;
    }

    /* 申请第 2 张 4 KB order-0 页：独立存放 bound_map (32768 bit)，失败即回滚第 1 张 */
    uint64 bound_phys = pcpu_arch_buddy_alloc_page_node(THIS_CCB->numa_node);
    if (bound_phys == 0ULL) {
        pcpu_arch_buddy_free_page(alloc_phys);
        return FALSE;
    }

    uint64 *alloc_map = (uint64 *)pcpu_arch_phys_to_virt(alloc_phys);
    uint64 *bound_map = (uint64 *)pcpu_arch_phys_to_virt(bound_phys);
    pcpu_memzero(alloc_map, PCPU_PAGE_SIZE);
    pcpu_memzero(bound_map, PCPU_PAGE_SIZE);

    /*
     * 注意：严禁覆盖 dir->populated_map！
     * 静态尾部混合目录（g_pcpu_tail_dir）中，静态区已预挂载的 4 KB 页标记必须永久保留。
     */
    dir->alloc_map = alloc_map;
    dir->bound_map = bound_map;

    if (dir_idx == g_pcpu_tail_dir && g_pcpu_tail_static_bits > 0U) {
        /*
         * 静态尾复用核心：
         * 1. 将 [0, g_pcpu_tail_static_bits) 永久置为已占用，锁死静态变量及其所在 4 KB 页；
         * 2. 在静态区最末一个 8 B 单元打上 bound_map 结束标记，使紧随其后的首个动态对象
         *    在释放时能够合法通过“非对象内部野指针”校验；
         * 3. 游标从静态区末尾精准起步，无缝复用静态末页剩余字节及本目录剩余 4 KB 页。
         */
        bitmap_set_range(alloc_map, 0U, g_pcpu_tail_static_bits);
        bitmap_set_bit(bound_map, g_pcpu_tail_static_bits - 1U);

        dir->free_bits   = (uint16)(PCPU_BMAP_BITS - g_pcpu_tail_static_bits);
        dir->first_free  = (uint16)g_pcpu_tail_static_bits;
        dir->high_water  = (uint16)g_pcpu_tail_static_bits;
        dir->contig_hint = dir->free_bits;
    } else {
        dir->free_bits   = (uint16)PCPU_BMAP_BITS;
        dir->first_free  = 0U;
        dir->high_water  = 0U;
        dir->contig_hint = (uint16)PCPU_BMAP_BITS;
    }

    pcpu_mask_clear(g_pcpu_uninit_mask, dir_idx);
    pcpu_mask_set(g_pcpu_avail_mask, dir_idx);
    g_pcpu_stat_active_dirs++;
    return TRUE;
}

static void pcpu_deactivate_dir(uint32 dir_idx) {
    pcpu_dir_entry_t *dir = &g_pcpu_dir[dir_idx];
    if (dir->alloc_map == NULL) {
        return;
    }

    uint64 alloc_phys = pcpu_arch_virt_to_phys(dir->alloc_map);
    uint64 bound_phys = pcpu_arch_virt_to_phys(dir->bound_map);

    dir->alloc_map   = NULL;
    dir->bound_map   = NULL;
    dir->free_bits   = 0U;
    dir->first_free  = 0U;
    dir->high_water  = 0U;
    dir->contig_hint = 0U;

    pcpu_mask_clear(g_pcpu_avail_mask, dir_idx);
    pcpu_mask_set(g_pcpu_uninit_mask, dir_idx);
    g_pcpu_stat_active_dirs--;

    pcpu_arch_buddy_free_page(alloc_phys);
    pcpu_arch_buddy_free_page(bound_phys);
}

/* =========================================================================
 * 3. 纯 4 KB 数据页按需 NUMA 挂载（含完整 OOM 原子回滚）与批量回收
 * ========================================================================= */

/* 回滚尚未暴露给任何调用者的临时映射页（rollback_mask 为 64-bit，覆盖 64 页） */
static void pcpu_rollback_pages(uint32 dir_idx, uint64 rollback_mask,
                                uint32 partial_pg, uint32 partial_cpu_end) {
    uint64 dir_base_off = ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;
    uint32 cpu;

    /* 1. 回滚当前失败页上已经分配映射的部分 CPU 副本 */
    if (partial_cpu_end > 0U) {
        uint64 pg_off = dir_base_off + (((uint64)partial_pg) << PCPU_PAGE_SHIFT);
        for (cpu = 0U; cpu < partial_cpu_end; cpu++) {
            uint64 phys = pcpu_arch_vmm_unmap_4k(pcpu_cpu_off_to_va(cpu, pg_off));
            if (phys != 0ULL) {
                pcpu_arch_buddy_free_page(phys);
            }
        }
    }

    /* 2. 回滚本次调用中先前已全核挂载成功的整页 */
    while (rollback_mask != 0ULL) {
        uint32 pg = pcpu_ctz64(rollback_mask);
        rollback_mask &= (rollback_mask - 1ULL);
        uint64 pg_off = dir_base_off + (((uint64)pg) << PCPU_PAGE_SHIFT);

        for (cpu = 0U; cpu < g_pcpu_nr_cpus; cpu++) {
            uint64 phys = pcpu_arch_vmm_unmap_4k(pcpu_cpu_off_to_va(cpu, pg_off));
            if (phys != 0ULL) {
                pcpu_arch_buddy_free_page(phys);
            }
        }
        g_pcpu_stat_pop_4k_pages--;
    }
}

/* 按需为目录内 [pg_start, pg_end] 尚未挂载的 4 KB 页向每核本地 NUMA 批页并映射 */
static boolean pcpu_populate_range(uint32 dir_idx, uint32 pg_start, uint32 pg_end) {
    pcpu_dir_entry_t *dir = &g_pcpu_dir[dir_idx];

    /* 构造 64 位页区间掩码（显式隔离 cnt == 64，防止 1ULL << 64 未定义行为） */
    uint32 cnt          = (pg_end - pg_start) + 1U;
    uint64 range_mask   = (cnt >= 64U) ? (~0ULL) : (((1ULL << cnt) - 1ULL) << pg_start);
    uint64 missing_mask = range_mask & (~dir->populated_map);

    if (missing_mask == 0ULL) {
        /* 命中静态尾已预映射页或热复用页：零页表操作直接返回 */
        return TRUE;
    }

    uint64 dir_base_off   = ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;
    uint64 newly_pop_mask = 0ULL;

    while (missing_mask != 0ULL) {
        uint32 pg = pcpu_ctz64(missing_mask);
        missing_mask &= (missing_mask - 1ULL);
        uint64 pg_off = dir_base_off + (((uint64)pg) << PCPU_PAGE_SHIFT);
        uint32 cpu;

        for (cpu = 0U; cpu < g_pcpu_nr_cpus; cpu++) {
            uint32 node = pcpu_arch_cpu_to_node(cpu);
            uint64 phys = pcpu_arch_buddy_alloc_page_node(node);
            if (phys == 0ULL) {
                pcpu_rollback_pages(dir_idx, newly_pop_mask, pg, cpu);
                return FALSE;
            }

            /* 映射前先经内核直接映射清零整页 */
            pcpu_memzero(pcpu_arch_phys_to_virt(phys), PCPU_PAGE_SIZE);

            uint64 vaddr = pcpu_cpu_off_to_va(cpu, pg_off);
            if (!pcpu_arch_vmm_map_4k(vaddr, phys)) {
                pcpu_arch_buddy_free_page(phys);
                pcpu_rollback_pages(dir_idx, newly_pop_mask, pg, cpu);
                return FALSE;
            }
        }

        newly_pop_mask |= (1ULL << pg);
        g_pcpu_stat_pop_4k_pages++;
    }

    dir->populated_map |= newly_pop_mask;
    return TRUE;
}

/* 批量解除空页映射 -> 发一次全核 TLB Shootdown -> 批量归还 Buddy（严守硬件一致性时序） */
static void pcpu_unpopulate_pages(uint32 dir_idx, uint64 unmap_mask) {
    uint64 dir_base_off = ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;
    uint64 phys_batch[PCPU_RECLAIM_BATCH_MAX];
    uint32 batch_cnt = 0U;
    uint32 i;

    while (unmap_mask != 0ULL) {
        uint32 pg = pcpu_ctz64(unmap_mask);
        unmap_mask &= (unmap_mask - 1ULL);
        uint64 pg_off = dir_base_off + (((uint64)pg) << PCPU_PAGE_SHIFT);
        uint32 cpu;

        for (cpu = 0U; cpu < g_pcpu_nr_cpus; cpu++) {
            uint64 phys = pcpu_arch_vmm_unmap_4k(pcpu_cpu_off_to_va(cpu, pg_off));
            if (phys != 0ULL) {
                phys_batch[batch_cnt++] = phys;

                if (batch_cnt == PCPU_RECLAIM_BATCH_MAX) {
                    pcpu_arch_tlb_shootdown_all();
                    for (i = 0U; i < batch_cnt; i++) {
                        pcpu_arch_buddy_free_page(phys_batch[i]);
                    }
                    batch_cnt = 0U;
                }
            }
        }

        g_pcpu_stat_pop_4k_pages--;
    }

    if (batch_cnt > 0U) {
        pcpu_arch_tlb_shootdown_all();
        for (i = 0U; i < batch_cnt; i++) {
            pcpu_arch_buddy_free_page(phys_batch[i]);
        }
    }
}

/* =========================================================================
 * 4. 单个 256 KB 目录内搜索与提交分配逻辑
 * ========================================================================= */

/*
 * 在已激活目录内查找满足对齐和长度要求的最低地址连续空闲位：
 * 找到返回 TRUE 并写出 *out_pos；找不到返回 FALSE（并在全扫后将 contig_hint 收紧至精确值）。
 */
static boolean pcpu_find_in_dir(pcpu_dir_entry_t *dir,
                                uint32 need_bits,
                                uint32 align_bits,
                                uint32 *out_pos) {
    if ((uint32)dir->free_bits < need_bits || (uint32)dir->contig_hint < need_bits) {
        return FALSE;
    }

    uint32 align_mask = align_bits - 1U;

    /*
     * O(1) Bump 极速路径：
     * first_free == high_water 说明高水位下方已无任何碎空洞，
     * 直接在高水位处按需对齐切分，完全无需触碰 4 KB alloc_map！
     */
    if (dir->first_free == dir->high_water) {
        uint32 aligned_pos = ((uint32)dir->high_water + align_mask) & (~align_mask);
        if (aligned_pos + need_bits <= PCPU_BMAP_BITS) {
            *out_pos = aligned_pos;
            return TRUE;
        }
        return FALSE;
    }

    /* 常规低地址优先扫描：遍历所有连续 0 区间，优先填充靠前空洞并顺带测量精确最大空洞 */
    const uint64 *alloc_map = dir->alloc_map;
    uint32 pos     = (uint32)dir->first_free;
    uint32 max_run = 0U;

    while (pos < PCPU_BMAP_BITS) {
        uint32 run_start = bitmap_find_next_zero(alloc_map, PCPU_BMAP_BITS, pos);
        if (run_start >= PCPU_BMAP_BITS) {
            break;
        }
        uint32 run_end = bitmap_find_next_one(alloc_map, PCPU_BMAP_BITS, run_start);
        uint32 run_len = run_end - run_start;
        if (run_len > max_run) {
            max_run = run_len;
        }

        uint32 aligned_start = (run_start + align_mask) & (~align_mask);
        if (aligned_start + need_bits <= run_end) {
            *out_pos = aligned_start;
            return TRUE;
        }
        pos = run_end;
    }

    /* 全扫未命中：将 contig_hint 精确收紧为真实最大连续空洞长度 */
    dir->contig_hint = (uint16)max_run;
    return FALSE;
}

/* 在目录 dir_idx 的 alloc_pos 处执行 4 KB 按需挂载、全核清零与双位图提交 */
static boolean pcpu_commit_in_dir(uint32 dir_idx, uint32 alloc_pos, uint32 need_bits) {
    pcpu_dir_entry_t *dir = &g_pcpu_dir[dir_idx];

    uint32 end_bit_incl = alloc_pos + need_bits - 1U;
    uint32 pg_start     = alloc_pos >> PCPU_BITS_PER_PAGE_SHIFT;
    uint32 pg_end       = end_bit_incl >> PCPU_BITS_PER_PAGE_SHIFT;

    /* 第一步：保证跨及的 4 KB 物理页均已按本地 NUMA 挂载就绪（失败自动回滚，不脏位图） */
    if (!pcpu_populate_range(dir_idx, pg_start, pg_end)) {
        return FALSE;
    }

    /* 第二步：全核清零对象区间（复用释放空洞或静态尾预映射页时同样保证全 0 语义） */
    uint64 obj_off   = (((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT) +
                       (((uint64)alloc_pos) << PCPU_MIN_ALLOC_SHIFT);
    uint64 obj_bytes = ((uint64)need_bits) << PCPU_MIN_ALLOC_SHIFT;
    uint32 cpu;
    for (cpu = 0U; cpu < g_pcpu_nr_cpus; cpu++) {
        pcpu_memzero((void *)pcpu_cpu_off_to_va(cpu, obj_off), obj_bytes);
    }

    /* 第三步：提交双位图（alloc_map 置满区间，bound_map 仅置末位） */
    bitmap_set_range(dir->alloc_map, alloc_pos, need_bits);
    bitmap_set_bit(dir->bound_map, end_bit_incl);

    /* 第四步：维护目录摘要游标 */
    dir->free_bits = (uint16)(dir->free_bits - (uint16)need_bits);
    if (alloc_pos + need_bits > (uint32)dir->high_water) {
        dir->high_water = (uint16)(alloc_pos + need_bits);
    }

    if (dir->free_bits == 0U) {
        dir->first_free  = (uint16)PCPU_BMAP_BITS;
        dir->contig_hint = 0U;
        pcpu_mask_clear(g_pcpu_avail_mask, dir_idx);
    } else {
        if (alloc_pos == (uint32)dir->first_free) {
            dir->first_free = (uint16)bitmap_find_next_zero(dir->alloc_map,
                                                            PCPU_BMAP_BITS,
                                                            alloc_pos + need_bits);
        }
        if (dir->first_free == dir->high_water) {
            dir->contig_hint = (uint16)(PCPU_BMAP_BITS - dir->high_water);
        } else if (dir->contig_hint > dir->free_bits) {
            dir->contig_hint = dir->free_bits;
        }
    }

    g_pcpu_stat_alloc_bytes += obj_bytes;
    return TRUE;
}

/* 优先扫描已激活目录（低地址优先，紧凑聚合热数据与页表） */
static uint64 pcpu_try_active_dirs(uint32 need_bits, uint32 align_bits) {
    uint32 dir_idx = g_pcpu_first_dyn_dir;
    while (dir_idx < PCPU_DIR_COUNT) {
        dir_idx = mask_find_next_one_range(g_pcpu_avail_mask, dir_idx, PCPU_DIR_COUNT);
        if (dir_idx >= PCPU_DIR_COUNT) {
            break;
        }

        uint32 alloc_pos = 0U;
        if (pcpu_find_in_dir(&g_pcpu_dir[dir_idx], need_bits, align_bits, &alloc_pos)) {
            if (!pcpu_commit_in_dir(dir_idx, alloc_pos, need_bits)) {
                return 0ULL; /* Buddy OOM，直接失败 */
            }
            return (((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT) +
                   (((uint64)alloc_pos) << PCPU_MIN_ALLOC_SHIFT);
        }

        dir_idx++;
    }
    return 0ULL;
}

/* 懒加载激活首个能容纳本次请求的未激活目录 */
static uint64 pcpu_try_uninit_dirs(uint32 need_bits, uint32 align_bits) {
    uint32 dir_idx = g_pcpu_first_dyn_dir;
    while (dir_idx < PCPU_DIR_COUNT) {
        dir_idx = mask_find_next_one_range(g_pcpu_uninit_mask, dir_idx, PCPU_DIR_COUNT);
        if (dir_idx >= PCPU_DIR_COUNT) {
            break;
        }

        /*
         * 静态尾混合目录预检优化：
         * 若静态区已占掉该目录大部分空间、剩余尾部放不下本次大对象/大对齐请求，
         * 直接跳过，无需白白向 Buddy 申请再释放 2 张位图页。
         */
        if (dir_idx == g_pcpu_tail_dir && g_pcpu_tail_static_bits > 0U) {
            uint32 align_mask  = align_bits - 1U;
            uint32 aligned_pos = (g_pcpu_tail_static_bits + align_mask) & (~align_mask);
            if (aligned_pos + need_bits > PCPU_BMAP_BITS) {
                dir_idx++;
                continue;
            }
        }

        if (!pcpu_activate_dir(dir_idx)) {
            return 0ULL; /* Buddy 位图页 OOM */
        }

        uint32 alloc_pos = 0U;
        if (!pcpu_find_in_dir(&g_pcpu_dir[dir_idx], need_bits, align_bits, &alloc_pos)) {
            pcpu_deactivate_dir(dir_idx);
            dir_idx++;
            continue;
        }

        if (!pcpu_commit_in_dir(dir_idx, alloc_pos, need_bits)) {
            /* 物理数据页挂载失败：归还刚激活的 2 张位图页，确保零泄漏 */
            pcpu_deactivate_dir(dir_idx);
            return 0ULL;
        }

        return (((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT) +
               (((uint64)alloc_pos) << PCPU_MIN_ALLOC_SHIFT);
    }
    return 0ULL;
}

/* =========================================================================
 * 5. 对外动态分配、释放与统计接口
 * ========================================================================= */

void *alloc_percpu_align(uint64 size, uint64 align) {
    if (!g_pcpu_dyn_ready || size == 0ULL) {
        return NULL;
    }

    if (align == 0ULL) {
        align = (uint64)PCPU_MIN_ALLOC_SIZE;
    }
    if ((align & (align - 1ULL)) != 0ULL || align > (uint64)PCPU_MAX_ALLOC_ALIGN) {
        return NULL;
    }
    if (align < (uint64)PCPU_MIN_ALLOC_SIZE) {
        align = (uint64)PCPU_MIN_ALLOC_SIZE;
    }

    uint64 size_aligned = pcpu_align_up_u64(size, (uint64)PCPU_MIN_ALLOC_SIZE);
    if (size_aligned > (uint64)PCPU_MAX_ALLOC_SIZE) {
        return NULL;
    }

    uint32 need_bits  = (uint32)(size_aligned >> PCPU_MIN_ALLOC_SHIFT);
    uint32 align_bits = (uint32)(align >> PCPU_MIN_ALLOC_SHIFT);
    uint64 result_off = 0ULL;

    pcpu_arch_lock();

    /* 先榨干所有已激活目录（低地址优先，含静态尾部混合目录），装不下再懒加载新目录 */
    result_off = pcpu_try_active_dirs(need_bits, align_bits);
    if (result_off == 0ULL) {
        result_off = pcpu_try_uninit_dirs(need_bits, align_bits);
    }

    pcpu_arch_unlock();
    return (void *)result_off;
}

void free_percpu(void *ptr) {
    if (ptr == NULL || !g_pcpu_dyn_ready) {
        return;
    }

    uint64 off = (uint64)ptr;

    /* 1. O(1) 基础合法性校验：越界、非 8 B 对齐、误释放静态区 */
    if (off >= PERCPU_WINDOW_SIZE || (off & ((uint64)PCPU_MIN_ALLOC_SIZE - 1ULL)) != 0ULL) {
        pcpu_arch_log_warn("percpu: free invalid or unaligned ptr", off, 0ULL);
        return;
    }
    if (off < g_pcpu_static_end_off) {
        pcpu_arch_log_warn("percpu: attempt to free static percpu var", off, g_pcpu_static_end_off);
        return;
    }

    uint32 dir_idx   = (uint32)(off >> PCPU_BMAP_SPAN_SHIFT);
    uint32 bit_start = (uint32)((off & (uint64)PCPU_BMAP_SPAN_MASK) >> PCPU_MIN_ALLOC_SHIFT);

    pcpu_arch_lock();

    pcpu_dir_entry_t *dir = &g_pcpu_dir[dir_idx];
    if (dir->alloc_map == NULL) {
        pcpu_arch_log_warn("percpu: free in unactivated dir", off, (uint64)dir_idx);
        pcpu_arch_unlock();
        return;
    }

    /* 2. 带外安全校验：拦截重复释放（Double-Free） */
    if (!bitmap_test_bit(dir->alloc_map, bit_start)) {
        pcpu_arch_log_warn("percpu: double free detected", off, (uint64)bit_start);
        pcpu_arch_unlock();
        return;
    }

    /* 3. 带外安全校验：拦截指向对象内部的野指针（前一位已占用但无结束边界标记） */
    if (bit_start > 0U &&
        bitmap_test_bit(dir->alloc_map, bit_start - 1U) &&
        !bitmap_test_bit(dir->bound_map, bit_start - 1U)) {
        pcpu_arch_log_warn("percpu: interior wild pointer free detected", off, (uint64)bit_start);
        pcpu_arch_unlock();
        return;
    }

    /* 4. O(1) 查 bound_map 定位对象末位并精确还原长度 */
    uint32 bit_end_incl = bitmap_find_next_one(dir->bound_map, PCPU_BMAP_BITS, bit_start);
    if (bit_end_incl >= PCPU_BMAP_BITS) {
        pcpu_arch_log_warn("percpu: bound_map corrupted", off, (uint64)bit_start);
        pcpu_arch_unlock();
        return;
    }

    uint32 bit_count = (bit_end_incl - bit_start) + 1U;

    /* 5. 清零双位图并维护目录摘要游标 */
    bitmap_clear_range(dir->alloc_map, bit_start, bit_count);
    bitmap_clear_bit(dir->bound_map, bit_end_incl);

    dir->free_bits = (uint16)(dir->free_bits + (uint16)bit_count);
    if (bit_start < (uint32)dir->first_free) {
        dir->first_free = (uint16)bit_start;
    }
    if ((bit_end_incl + 1U) == (uint32)dir->high_water) {
        dir->high_water = (uint16)bit_start;
    }
    dir->contig_hint = dir->free_bits;
    pcpu_mask_set(g_pcpu_avail_mask, dir_idx);

    g_pcpu_stat_alloc_bytes -= (((uint64)bit_count) << PCPU_MIN_ALLOC_SHIFT);

    /*
     * 6. 单缓存行空页检测与回收：
     *    纯动态 4 KB 页一旦全空立即批量解映射 + 刷 TLB + 归还 Buddy；
     *    静态尾共享页因前置静态位恒为 1，pcpu_page_is_empty 恒返回 FALSE，绝不误释放。
     */
    uint32 pg_start   = bit_start >> PCPU_BITS_PER_PAGE_SHIFT;
    uint32 pg_end     = bit_end_incl >> PCPU_BITS_PER_PAGE_SHIFT;
    uint64 unmap_mask = 0ULL;
    uint32 pg;

    for (pg = pg_start; pg <= pg_end; pg++) {
        if ((dir->populated_map & (1ULL << pg)) != 0ULL &&
            pcpu_page_is_empty(dir->alloc_map, pg)) {
            unmap_mask |= (1ULL << pg);
        }
    }

    if (unmap_mask != 0ULL) {
        dir->populated_map &= (~unmap_mask);
        pcpu_unpopulate_pages(dir_idx, unmap_mask);
    }

    /*
     * 7. 空目录懒卸载：
     *    若目录内所有动态位全部排空（混合尾目录为 32768 - static_bits，普通目录为 32768），
     *    将 2 张 4 KB 位图页一并归还 Buddy（静态尾目录的 populated_map 仍保留不动）。
     */
    uint32 empty_free_bits = (dir_idx == g_pcpu_tail_dir)
                                 ? (PCPU_BMAP_BITS - g_pcpu_tail_static_bits)
                                 : PCPU_BMAP_BITS;
    if ((uint32)dir->free_bits == empty_free_bits) {
        pcpu_deactivate_dir(dir_idx);
    }

    pcpu_arch_unlock();
}

void alloc_percpu_get_stats(pcpu_stats_t *out_stats) {
    if (out_stats == NULL) {
        return;
    }

    pcpu_arch_lock();
    out_stats->nr_cpus            = g_pcpu_nr_cpus;
    out_stats->static_4k_pages    = g_pcpu_stat_static_4k_pages;
    out_stats->active_dirs        = g_pcpu_stat_active_dirs;
    out_stats->populated_4k_pages = g_pcpu_stat_pop_4k_pages;
    out_stats->static_end_off     = g_pcpu_static_end_off;
    out_stats->total_alloc_bytes  = g_pcpu_stat_alloc_bytes;
    pcpu_arch_unlock();
}

/* =========================================================================
 * 6. 平台底层适配钩子实现（对接 MOS_UEFI 现有 PMM / VMM / TLB / Printk）
 * ========================================================================= */

uint32 pcpu_arch_cpu_to_node(uint32 cpu_id) {
    return cpu_lid_to_numa_lid(cpu_id);
}

void *pcpu_arch_phys_to_virt(uint64 phys_addr) {
    return (void *)(phys_addr + vm_layout.direct_map_start);
}

uint64 pcpu_arch_virt_to_phys(const void *virt_addr) {
    return (uint64)virt_addr - vm_layout.direct_map_start;
}

uint64 pcpu_arch_buddy_alloc_page_node(uint32 node_id) {
    page_t *page = alloc_pages_node(0U, (uint8)node_id);
    if (page == NULL) {
        return 0ULL;
    }
    return page_to_pa(page);
}

void pcpu_arch_buddy_free_page(uint64 phys_addr) {
    if (phys_addr == 0ULL) {
        return;
    }
    free_pages(pa_to_page(phys_addr));
}

boolean pcpu_arch_vmm_map_4k(uint64 vaddr, uint64 phys_addr) {
    vm_status_e st = vm_map_range(
        &kernel_space,
        vaddr,
        phys_addr,
        PAGE_4K_SIZE,
        PAGE_KERNEL_DATA_RW | SW_FLAG_MAX_4K
    );
    return (st == VM_SUCCESS) ? TRUE : FALSE;
}

uint64 pcpu_arch_vmm_unmap_4k(uint64 vaddr) {
    uint64 phys = 0ULL;
    vm_page_lvl_e lvl = PAGE_LVL_4K;

    if (vm_query(&kernel_space, vaddr, &phys, NULL, &lvl) != VM_SUCCESS) {
        return 0ULL;
    }
    if (lvl != PAGE_LVL_4K) {
        return 0ULL;
    }

    /* 仅拆除页表项，物理页归还留待外层完成全核 TLB Shootdown 后统一执行 */
    if (vm_unmap_range(&kernel_space, vaddr, PAGE_4K_SIZE, UNMAP_FLAG_NONE) != VM_SUCCESS) {
        return 0ULL;
    }
    return phys & PAGE_4K_MASK;
}

void pcpu_arch_tlb_shootdown_all(void) {
    /*
     * 刷新本核全量 TLB（含 Global 页）；
     * 多核 IPI 广播就绪后，在此处补充向其他在线核广播 TLB Shootdown IPI。
     */
    tlb_flush_all();
}

static uint32 g_pcpu_lock = 0U;

void pcpu_arch_lock(void) {
    spin_lock(&g_pcpu_lock);
}

void pcpu_arch_unlock(void) {
    spin_unlock(&g_pcpu_lock);
}

void pcpu_arch_log_warn(const char *msg, uint64 arg1, uint64 arg2) {
    PR_WARN("%s (arg1=%#lx, arg2=%#lx)\n", msg, arg1, arg2);
}