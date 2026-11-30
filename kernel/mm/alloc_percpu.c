#include "alloc_percpu_internal.h"
#include "pmm.h"
#include "vmm.h"
#include "tlb.h"
#include "printk.h"
#include "../x64/numa_node.h"

extern vm_space_t kernel_space;

/* 批量回收空页时的栈上物理页帧暂存上限（512 B 栈空间，零堆依赖，大幅压缩跨核 TLB IPI 次数） */
#define PCPU_RECLAIM_BATCH_MAX  64U

/* =========================================================================
 * 0. 运行期常驻全局控制块（全子系统唯一全局实例，位于核心 .bss 不被 init 丢弃）
 * ========================================================================= */
pcpu_mgr_t g_pcpu;

uint64 alloc_percpu_get_base(void) {
    return g_pcpu.vaddr_base;
}

uint32 alloc_percpu_get_nr_cpus(void) {
    return g_pcpu.nr_cpus;
}

/* 为指定逻辑 CPU 核心写入 IA32_GS_BASE（常驻 .text，兼容后续 AP 上线与热插拔） */
void alloc_percpu_setup_cpu_gs(uint32 cpu_id) {
    if (g_pcpu.state == (uint8)PCPU_STATE_UNINIT || cpu_id >= g_pcpu.nr_cpus) {
        return;
    }

    uint64 gs_base = pcpu_cpu_off_to_va(cpu_id, 0ULL);
    uint32 lo = (uint32)(gs_base & 0xFFFFFFFFULL);
    uint32 hi = (uint32)(gs_base >> 32);

    __asm__ __volatile__("wrmsr" :: "c"(GS_BASE_MSR), "a"(lo), "d"(hi) : "memory");
}

/* =========================================================================
 * 1. 位图检索原语（64 位字级快速跳过，无未定义移位）
 * ========================================================================= */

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

/*
 * 在 [0, limit_bit) 内逆向查找最高位为 1 的下标，全 0 时返回 limit_bit。
 * 用于释放高水位末端对象时精确回退 high_water，确保尾部空闲区间始终无漂移。
 */
static uint32 bitmap_find_prev_one(const uint64 *map, uint32 limit_bit) {
    if (limit_bit == 0U) {
        return 0U;
    }
    uint32 idx = limit_bit - 1U;
    uint32 w   = idx >> 6;
    uint32 bit = idx & 63U;
    uint64 val = map[w] & (~0ULL >> (63U - bit));

    while (val == 0ULL) {
        if (w == 0U) {
            return limit_bit;
        }
        w--;
        val = map[w];
    }

    return (w << 6) + (63U - pcpu_clz64(val));
}

/* 在 512 位目录摘要掩码 [start, end) 内查找下一个置 1 的目录号，未找到返回 end */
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
 * 检查目录内第 pg 张 4 KB 页对应的 512 bit 是否全部为 0。
 * 注：静态页前置保留位恒为 1，此处必定返回 FALSE，天然保护静态物理页不被回收。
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
 * 2. 纯动态目录双位图页懒激活与卸载（完全统一逻辑，无静态尾分支）
 * ========================================================================= */

static boolean pcpu_activate_dir(uint32 dir_idx) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];

    /* 申请 2 张独立 4 KB order-0 页（走当前核 PCP 快路径，分别存 alloc_map / bound_map） */
    uint64 alloc_phys = pcpu_arch_buddy_alloc_page_node(THIS_CCB->numa_node);
    if (alloc_phys == 0ULL) {
        return FALSE;
    }

    uint64 bound_phys = pcpu_arch_buddy_alloc_page_node(THIS_CCB->numa_node);
    if (bound_phys == 0ULL) {
        pcpu_arch_buddy_free_page(alloc_phys);
        return FALSE;
    }

    uint64 *alloc_map = (uint64 *)pcpu_arch_phys_to_virt(alloc_phys);
    uint64 *bound_map = (uint64 *)pcpu_arch_phys_to_virt(bound_phys);
    pcpu_memzero(alloc_map, PCPU_PAGE_SIZE);
    pcpu_memzero(bound_map, PCPU_PAGE_SIZE);

    dir->alloc_map     = alloc_map;
    dir->bound_map     = bound_map;
    dir->populated_map = 0ULL;
    dir->free_bits     = (uint16)PCPU_BMAP_BITS;
    dir->first_free    = 0U;
    dir->high_water    = 0U;
    dir->contig_hint   = (uint16)PCPU_BMAP_BITS;

    pcpu_mask_clear(g_pcpu.uninit_mask, dir_idx);
    pcpu_mask_set(g_pcpu.avail_mask, dir_idx);
    g_pcpu.stat_active_dirs++;
    return TRUE;
}

static void pcpu_deactivate_dir(uint32 dir_idx) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];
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

    pcpu_mask_clear(g_pcpu.avail_mask, dir_idx);
    pcpu_mask_set(g_pcpu.uninit_mask, dir_idx);
    g_pcpu.stat_active_dirs--;

    pcpu_arch_buddy_free_page(alloc_phys);
    pcpu_arch_buddy_free_page(bound_phys);
}

/* =========================================================================
 * 3. 纯 4 KB 数据页按需 NUMA 挂载（含跨目录 OOM 原子回滚）与批量回收
 * ========================================================================= */

static void pcpu_rollback_pages(uint32 dir_idx, uint64 rollback_mask,
                                uint32 partial_pg, uint32 partial_cpu_end) {
    uint64 dir_base_off = ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;
    uint32 cpu;

    /* 1. 回滚当前失败页上已经映射的部分 CPU 副本 */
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

        for (cpu = 0U; cpu < g_pcpu.nr_cpus; cpu++) {
            uint64 phys = pcpu_arch_vmm_unmap_4k(pcpu_cpu_off_to_va(cpu, pg_off));
            if (phys != 0ULL) {
                pcpu_arch_buddy_free_page(phys);
            }
        }
        g_pcpu.stat_pop_4k_pages--;
    }
}

/*
 * 按需为目录内 [pg_start, pg_end] 尚未挂载的 4 KB 页向各核本地 NUMA 批页并映射；
 * 若 out_newly_pop 非 NULL，传出本次新挂载的页掩码，供跨目录第二段 OOM 时整体回滚。
 */
static boolean pcpu_populate_range(uint32 dir_idx, uint32 pg_start, uint32 pg_end,
                                   uint64 *out_newly_pop) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];
    uint32 cnt            = (pg_end - pg_start) + 1U;
    uint64 range_mask     = (cnt >= 64U) ? (~0ULL) : (((1ULL << cnt) - 1ULL) << pg_start);
    uint64 missing_mask   = range_mask & (~dir->populated_map);

    if (out_newly_pop != NULL) {
        *out_newly_pop = 0ULL;
    }
    if (missing_mask == 0ULL) {
        return TRUE;
    }

    uint64 dir_base_off   = ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;
    uint64 newly_pop_mask = 0ULL;

    while (missing_mask != 0ULL) {
        uint32 pg = pcpu_ctz64(missing_mask);
        missing_mask &= (missing_mask - 1ULL);
        uint64 pg_off = dir_base_off + (((uint64)pg) << PCPU_PAGE_SHIFT);
        uint32 cpu;

        for (cpu = 0U; cpu < g_pcpu.nr_cpus; cpu++) {
            uint32 node = pcpu_arch_cpu_to_node(cpu);
            uint64 phys = pcpu_arch_buddy_alloc_page_node(node);
            if (phys == 0ULL) {
                pcpu_rollback_pages(dir_idx, newly_pop_mask, pg, cpu);
                return FALSE;
            }

            pcpu_memzero(pcpu_arch_phys_to_virt(phys), PCPU_PAGE_SIZE);

            uint64 vaddr = pcpu_cpu_off_to_va(cpu, pg_off);
            if (!pcpu_arch_vmm_map_4k(vaddr, phys)) {
                pcpu_arch_buddy_free_page(phys);
                pcpu_rollback_pages(dir_idx, newly_pop_mask, pg, cpu);
                return FALSE;
            }
        }

        newly_pop_mask |= (1ULL << pg);
        g_pcpu.stat_pop_4k_pages++;
    }

    dir->populated_map |= newly_pop_mask;
    if (out_newly_pop != NULL) {
        *out_newly_pop = newly_pop_mask;
    }
    return TRUE;
}

/* 批量解除空页映射 -> 全核 TLB Shootdown -> 批量归还 Buddy（严守硬件一致性时序） */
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

        for (cpu = 0U; cpu < g_pcpu.nr_cpus; cpu++) {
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

        g_pcpu.stat_pop_4k_pages--;
    }

    if (batch_cnt > 0U) {
        pcpu_arch_tlb_shootdown_all();
        for (i = 0U; i < batch_cnt; i++) {
            pcpu_arch_buddy_free_page(phys_batch[i]);
        }
    }
}

/* =========================================================================
 * 4. 前端紧凑对齐搜索与单/跨目录提交引擎
 * ========================================================================= */

/*
 * 在单个已激活目录内查找满足对齐与长度要求的最低地址空闲区间：
 * 找到返回 TRUE 并写出 *out_pos；找不到返回 FALSE 并同步收紧 contig_hint。
 */
static boolean pcpu_find_in_dir(pcpu_dir_entry_t *dir,
                                uint32 need_bits,
                                uint32 align_bits,
                                uint32 *out_pos) {
    if ((uint32)dir->free_bits < need_bits || (uint32)dir->contig_hint < need_bits) {
        return FALSE;
    }

    uint32 align_mask = align_bits - 1U;

    /* O(1) Bump 极速路径：高水位下方无任何空洞，直接按对齐推进 */
    if (dir->first_free == dir->high_water) {
        uint32 aligned_pos = ((uint32)dir->high_water + align_mask) & (~align_mask);
        if (aligned_pos + need_bits <= PCPU_BMAP_BITS) {
            *out_pos = aligned_pos;
            return TRUE;
        }
        return FALSE;
    }

    /* 低地址优先扫描：填补靠前碎片空洞，并顺带测得精确最大连续空洞 */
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

    dir->contig_hint = (uint16)max_run;
    return FALSE;
}

/*
 * 检查目录尾部 [high_water, 32768) 能否作为跨目录分配的对齐起点：
 * 仅当对齐后的起始位真正落在本目录内（aligned_pos < 32768）且本目录余量不足（part1 < need_bits）
 * 时返回 TRUE，拆出本目录尾段 part1 与下一目录头段 part2。
 */
static inline boolean pcpu_calc_tail_span(const pcpu_dir_entry_t *dir,
                                          uint32 need_bits,
                                          uint32 align_bits,
                                          uint32 *out_pos,
                                          uint32 *out_part1,
                                          uint32 *out_part2) {
    uint32 tail_start = (uint32)dir->high_water;
    if (tail_start >= PCPU_BMAP_BITS) {
        return FALSE;
    }

    uint32 align_mask  = align_bits - 1U;
    uint32 aligned_pos = (tail_start + align_mask) & (~align_mask);
    if (aligned_pos >= PCPU_BMAP_BITS) {
        /* 尾部剩余空间连对齐起点都放不下，应直接从下一目录偏移 0 起步 */
        return FALSE;
    }

    uint32 part1 = PCPU_BMAP_BITS - aligned_pos;
    if (part1 >= need_bits) {
        return FALSE;
    }

    *out_pos   = aligned_pos;
    *out_part1 = part1;
    *out_part2 = need_bits - part1;
    return TRUE;
}

/* 检查已激活目录头部 [0, len) 是否完全空闲，供跨目录衔接判定 */
static inline boolean pcpu_dir_head_is_free(const pcpu_dir_entry_t *next_dir, uint32 len) {
    if (next_dir->first_free > 0U || (uint32)next_dir->free_bits < len) {
        return FALSE;
    }
    return (bitmap_find_next_one(next_dir->alloc_map, len, 0U) == len) ? TRUE : FALSE;
}

/* 提交单个目录内一段分配切片的位图与游标更新 */
static void pcpu_mark_dir_alloc(uint32 dir_idx, uint32 pos, uint32 bits, boolean set_bound_end) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];

    bitmap_set_range(dir->alloc_map, pos, bits);
    if (set_bound_end) {
        bitmap_set_bit(dir->bound_map, pos + bits - 1U);
    }

    dir->free_bits = (uint16)(dir->free_bits - (uint16)bits);
    if (pos + bits > (uint32)dir->high_water) {
        dir->high_water = (uint16)(pos + bits);
    }

    if (dir->free_bits == 0U) {
        dir->first_free  = (uint16)PCPU_BMAP_BITS;
        dir->contig_hint = 0U;
        pcpu_mask_clear(g_pcpu.avail_mask, dir_idx);
    } else {
        if (pos == (uint32)dir->first_free) {
            dir->first_free = (uint16)bitmap_find_next_zero(dir->alloc_map,
                                                            PCPU_BMAP_BITS,
                                                            pos + bits);
        }
        if (dir->first_free == dir->high_water) {
            dir->contig_hint = (uint16)(PCPU_BMAP_BITS - dir->high_water);
        } else if (dir->contig_hint > dir->free_bits) {
            dir->contig_hint = dir->free_bits;
        }
    }
}

/*
 * 统一提交单目录（part2 == 0）或跨两目录（part2 > 0）的对象分配：
 * 先按本地 NUMA 挂载全部跨及的 4 KB 页（任意步骤 OOM 均原子回滚），再全核清零并提交双位图。
 */
static boolean pcpu_commit_span(uint32 dir_idx, uint32 alloc_pos, uint32 part1, uint32 part2) {
    uint32 pg0_start  = alloc_pos >> PCPU_BITS_PER_PAGE_SHIFT;
    uint32 pg0_end    = (alloc_pos + part1 - 1U) >> PCPU_BITS_PER_PAGE_SHIFT;
    uint64 newly_pop0 = 0ULL;

    /* 第一步：挂载首目录跨及的 4 KB 页 */
    if (!pcpu_populate_range(dir_idx, pg0_start, pg0_end, &newly_pop0)) {
        return FALSE;
    }

    /* 第二步：若跨入下一目录，挂载次目录头部 4 KB 页；失败时连同首目录新页一并回滚 */
    if (part2 > 0U) {
        uint32 pg1_end = (part2 - 1U) >> PCPU_BITS_PER_PAGE_SHIFT;
        if (!pcpu_populate_range(dir_idx + 1U, 0U, pg1_end, NULL)) {
            if (newly_pop0 != 0ULL) {
                g_pcpu.dirs[dir_idx].populated_map &= (~newly_pop0);
                pcpu_rollback_pages(dir_idx, newly_pop0, 0U, 0U);
            }
            return FALSE;
        }
    }

    /* 第三步：窗口内相邻目录虚拟地址严格连续，一次全核清零整个对象区间 */
    uint64 obj_off   = (((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT) +
                       (((uint64)alloc_pos) << PCPU_MIN_ALLOC_SHIFT);
    uint64 obj_bytes = ((uint64)(part1 + part2)) << PCPU_MIN_ALLOC_SHIFT;
    uint32 cpu;
    for (cpu = 0U; cpu < g_pcpu.nr_cpus; cpu++) {
        pcpu_memzero((void *)pcpu_cpu_off_to_va(cpu, obj_off), obj_bytes);
    }

    /* 第四步：提交双位图（跨目录对象仅在次目录真实末位打 bound_map 结束标记） */
    pcpu_mark_dir_alloc(dir_idx, alloc_pos, part1, (part2 == 0U) ? TRUE : FALSE);
    if (part2 > 0U) {
        pcpu_mark_dir_alloc(dir_idx + 1U, 0U, part2, TRUE);
    }

    g_pcpu.stat_alloc_bytes += obj_bytes;
    return TRUE;
}

/*
 * 第一轮分配（零新目录激活，低地址靠前优先）：
 * 依次扫描所有已激活目录，先尝试目录内分配；放不下但尾部可对齐时，尝试跨接到已激活的下一目录头部。
 */
static uint64 pcpu_try_active_alloc(uint32 need_bits, uint32 align_bits, boolean *out_oom) {
    uint32 dir_idx = 0U;

    while (dir_idx < PCPU_DIR_COUNT) {
        dir_idx = mask_find_next_one_range(g_pcpu.avail_mask, dir_idx, PCPU_DIR_COUNT);
        if (dir_idx >= PCPU_DIR_COUNT) {
            break;
        }

        pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];
        uint32 alloc_pos = 0U;

        /* 1. 优先在当前目录内部低地址分配 */
        if (pcpu_find_in_dir(dir, need_bits, align_bits, &alloc_pos)) {
            if (!pcpu_commit_span(dir_idx, alloc_pos, need_bits, 0U)) {
                *out_oom = TRUE;
                return 0ULL;
            }
            return (((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT) +
                   (((uint64)alloc_pos) << PCPU_MIN_ALLOC_SHIFT);
        }

        /* 2. 当前目录尾部可对齐且下一目录已激活且头部空闲：无缝跨接，消灭边界空洞 */
        uint32 part1 = 0U;
        uint32 part2 = 0U;
        if ((dir_idx + 1U) < PCPU_DIR_COUNT &&
            g_pcpu.dirs[dir_idx + 1U].alloc_map != NULL &&
            pcpu_calc_tail_span(dir, need_bits, align_bits, &alloc_pos, &part1, &part2) &&
            pcpu_dir_head_is_free(&g_pcpu.dirs[dir_idx + 1U], part2)) {
            if (!pcpu_commit_span(dir_idx, alloc_pos, part1, part2)) {
                *out_oom = TRUE;
                return 0ULL;
            }
            return (((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT) +
                   (((uint64)alloc_pos) << PCPU_MIN_ALLOC_SHIFT);
        }

        dir_idx++;
    }

    return 0ULL;
}

/*
 * 第二轮分配（按需激活最低地址新目录，仍严格保持向前端靠拢）：
 * 若新目录的前驱目录处于激活态且尾部存在可对齐余量，则从前驱目录尾部对齐起跳、溢出部分落入新目录头部；
 * 仅当前驱目录已满或无法满足对齐起点时，才直接从新目录偏移 0 分配。
 */
static uint64 pcpu_try_expand_alloc(uint32 need_bits, uint32 align_bits) {
    uint32 next_idx = mask_find_next_one_range(g_pcpu.uninit_mask, 0U, PCPU_DIR_COUNT);
    if (next_idx >= PCPU_DIR_COUNT) {
        return 0ULL; /* 128 MB 虚拟窗口全部耗尽 */
    }

    uint32 start_dir = next_idx;
    uint32 alloc_pos = 0U;
    uint32 part1     = need_bits;
    uint32 part2     = 0U;

    /* 优先尝试向前驱激活目录的尾部靠拢衔接 */
    if (next_idx > 0U && g_pcpu.dirs[next_idx - 1U].alloc_map != NULL) {
        uint32 tail_pos   = 0U;
        uint32 tail_part1 = 0U;
        uint32 tail_part2 = 0U;
        if (pcpu_calc_tail_span(&g_pcpu.dirs[next_idx - 1U],
                                need_bits, align_bits,
                                &tail_pos, &tail_part1, &tail_part2)) {
            start_dir = next_idx - 1U;
            alloc_pos = tail_pos;
            part1     = tail_part1;
            part2     = tail_part2;
        }
    }

    if (!pcpu_activate_dir(next_idx)) {
        return 0ULL; /* Buddy 位图页 OOM */
    }

    if (!pcpu_commit_span(start_dir, alloc_pos, part1, part2)) {
        /* 数据页挂载失败：立即归还刚激活的 2 张位图页，确保零泄漏 */
        pcpu_deactivate_dir(next_idx);
        return 0ULL;
    }

    return (((uint64)start_dir) << PCPU_BMAP_SPAN_SHIFT) +
           (((uint64)alloc_pos) << PCPU_MIN_ALLOC_SHIFT);
}

/* =========================================================================
 * 5. 单目录切片释放辅助（统一空页回收与空目录卸载）
 * ========================================================================= */

static void pcpu_free_dir_slice(uint32 dir_idx,
                                uint32 bit_start,
                                uint32 bit_count,
                                boolean clear_bound_end) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];
    uint32 bit_end_incl   = bit_start + bit_count - 1U;

    /* 1. 清零双位图 */
    bitmap_clear_range(dir->alloc_map, bit_start, bit_count);
    if (clear_bound_end) {
        bitmap_clear_bit(dir->bound_map, bit_end_incl);
    }

    /* 2. 维护空闲计数与精确高水位（释放顶端对象时逆向紧缩 high_water） */
    dir->free_bits = (uint16)(dir->free_bits + (uint16)bit_count);
    if (bit_start < (uint32)dir->first_free) {
        dir->first_free = (uint16)bit_start;
    }
    if ((bit_end_incl + 1U) == (uint32)dir->high_water) {
        uint32 prev_one = bitmap_find_prev_one(dir->alloc_map, bit_start);
        dir->high_water = (prev_one < bit_start) ? (uint16)(prev_one + 1U) : 0U;
    }
    dir->contig_hint = (dir->first_free == dir->high_water)
                           ? (uint16)(PCPU_BMAP_BITS - dir->high_water)
                           : dir->free_bits;
    pcpu_mask_set(g_pcpu.avail_mask, dir_idx);

    /* 3. 单缓存行空页检测与批量回收（含静态前置位的页恒非空，绝不误释放） */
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
     * 4. 统一空目录懒卸载：
     *    仅当目录全部 32768 bit 均为空闲时才归还 2 张位图页给 Buddy。
     *    静态尾目录因前置静态位永久置 1，free_bits 恒 < 32768，天然永不触发停用。
     */
    if ((uint32)dir->free_bits == PCPU_BMAP_BITS) {
        pcpu_deactivate_dir(dir_idx);
    }
}

/* =========================================================================
 * 6. 对外动态分配、释放与统计接口
 * ========================================================================= */

void *alloc_percpu_align(uint64 size, uint64 align) {
    if (g_pcpu.state != (uint8)PCPU_STATE_READY || size == 0ULL) {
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

    uint32  need_bits  = (uint32)(size_aligned >> PCPU_MIN_ALLOC_SHIFT);
    uint32  align_bits = (uint32)(align >> PCPU_MIN_ALLOC_SHIFT);
    uint64  result_off = 0ULL;
    boolean oom        = FALSE;

    pcpu_arch_lock();

    /* 第一轮：优先复用已有激活目录（含目录内空洞与相邻已激活目录的尾部跨接） */
    result_off = pcpu_try_active_alloc(need_bits, align_bits, &oom);

    /* 第二轮：现有激活目录确无可用空间时，按需激活新目录并优先与前驱尾部无缝衔接 */
    if (result_off == 0ULL && !oom) {
        result_off = pcpu_try_expand_alloc(need_bits, align_bits);
    }

    pcpu_arch_unlock();
    return (void *)result_off;
}

void free_percpu(void *ptr) {
    if (ptr == NULL || g_pcpu.state != (uint8)PCPU_STATE_READY) {
        return;
    }

    uint64 off = (uint64)ptr;

    /* 1. O(1) 基础合法性校验：越界、未按 8 B 对齐、误释放静态区 */
    if (off >= PERCPU_WINDOW_SIZE || (off & ((uint64)PCPU_MIN_ALLOC_SIZE - 1ULL)) != 0ULL) {
        pcpu_arch_log_warn("percpu: free invalid or unaligned ptr", off, 0ULL);
        return;
    }
    if (off < g_pcpu.static_end_off) {
        pcpu_arch_log_warn("percpu: attempt to free static percpu var", off, g_pcpu.static_end_off);
        return;
    }

    uint32 dir_idx   = (uint32)(off >> PCPU_BMAP_SPAN_SHIFT);
    uint32 bit_start = (uint32)((off & (uint64)PCPU_BMAP_SPAN_MASK) >> PCPU_MIN_ALLOC_SHIFT);

    pcpu_arch_lock();

    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];
    if (dir->alloc_map == NULL) {
        pcpu_arch_log_warn("percpu: free in unactivated dir", off, (uint64)dir_idx);
        pcpu_arch_unlock();
        return;
    }

    /* 2. 带外校验：拦截重复释放（Double-Free） */
    if (!bitmap_test_bit(dir->alloc_map, bit_start)) {
        pcpu_arch_log_warn("percpu: double free detected", off, (uint64)bit_start);
        pcpu_arch_unlock();
        return;
    }

    /* 3. 带外校验：拦截指向对象内部的野指针（兼容跨目录对象恰好落在次目录 bit 0 的场景） */
    if (bit_start > 0U) {
        if (bitmap_test_bit(dir->alloc_map, bit_start - 1U) &&
            !bitmap_test_bit(dir->bound_map, bit_start - 1U)) {
            pcpu_arch_log_warn("percpu: interior wild pointer free detected", off, (uint64)bit_start);
            pcpu_arch_unlock();
            return;
        }
    } else if (dir_idx > 0U) {
        pcpu_dir_entry_t *prev_dir = &g_pcpu.dirs[dir_idx - 1U];
        if (prev_dir->alloc_map != NULL &&
            bitmap_test_bit(prev_dir->alloc_map, PCPU_BMAP_BITS - 1U) &&
            !bitmap_test_bit(prev_dir->bound_map, PCPU_BMAP_BITS - 1U)) {
            pcpu_arch_log_warn("percpu: cross-dir interior wild pointer detected", off, (uint64)dir_idx);
            pcpu_arch_unlock();
            return;
        }
    }

    /* 4. O(1) 查 bound_map 还原对象长度（自动识别单目录与跨目录对象） */
    uint32 bit_end_incl = bitmap_find_next_one(dir->bound_map, PCPU_BMAP_BITS, bit_start);
    uint32 part1        = 0U;
    uint32 part2        = 0U;

    if (bit_end_incl < PCPU_BMAP_BITS) {
        /* 常规单目录对象 */
        part1 = (bit_end_incl - bit_start) + 1U;
    } else {
        /* 本目录无结束标记：说明对象跨接到了 dir_idx + 1 头部 */
        if ((dir_idx + 1U) >= PCPU_DIR_COUNT || g_pcpu.dirs[dir_idx + 1U].alloc_map == NULL) {
            pcpu_arch_log_warn("percpu: cross-dir bound_map corrupted", off, (uint64)bit_start);
            pcpu_arch_unlock();
            return;
        }
        uint32 next_end_incl = bitmap_find_next_one(g_pcpu.dirs[dir_idx + 1U].bound_map,
                                                    PCPU_BMAP_BITS, 0U);
        if (next_end_incl >= PCPU_BMAP_BITS) {
            pcpu_arch_log_warn("percpu: next-dir bound_map corrupted", off, (uint64)(dir_idx + 1U));
            pcpu_arch_unlock();
            return;
        }
        part1 = PCPU_BMAP_BITS - bit_start;
        part2 = next_end_incl + 1U;
    }

    /* 5. 释放对应目录切片并同步扣减总分配字节数 */
    g_pcpu.stat_alloc_bytes -= (((uint64)(part1 + part2)) << PCPU_MIN_ALLOC_SHIFT);

    pcpu_free_dir_slice(dir_idx, bit_start, part1, (part2 == 0U) ? TRUE : FALSE);
    if (part2 > 0U) {
        pcpu_free_dir_slice(dir_idx + 1U, 0U, part2, TRUE);
    }

    pcpu_arch_unlock();
}

void alloc_percpu_get_stats(pcpu_stats_t *out_stats) {
    if (out_stats == NULL) {
        return;
    }

    pcpu_arch_lock();
    out_stats->nr_cpus            = g_pcpu.nr_cpus;
    out_stats->static_4k_pages    = g_pcpu.stat_static_4k_pages;
    out_stats->active_dirs        = g_pcpu.stat_active_dirs;
    out_stats->populated_4k_pages = g_pcpu.stat_pop_4k_pages;
    out_stats->static_end_off     = g_pcpu.static_end_off;
    out_stats->total_alloc_bytes  = g_pcpu.stat_alloc_bytes;
    pcpu_arch_unlock();
}

/* =========================================================================
 * 7. 平台底层适配钩子实现（对接 MOS_UEFI 现有 PMM / VMM / TLB / Printk）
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
    uint64 phys       = 0ULL;
    vm_page_lvl_e lvl = PAGE_LVL_4K;

    if (vm_query(&kernel_space, vaddr, &phys, NULL, &lvl) != VM_SUCCESS) {
        return 0ULL;
    }
    if (lvl != PAGE_LVL_4K) {
        return 0ULL;
    }

    if (vm_unmap_range(&kernel_space, vaddr, PAGE_4K_SIZE, UNMAP_FLAG_NONE) != VM_SUCCESS) {
        return 0ULL;
    }
    return phys & PAGE_4K_MASK;
}

void pcpu_arch_tlb_shootdown_all(void) {
    tlb_flush_all();
}

void pcpu_arch_lock(void) {
    spin_lock(&g_pcpu.lock);
}

void pcpu_arch_unlock(void) {
    spin_unlock(&g_pcpu.lock);
}

void pcpu_arch_log_warn(const char *msg, uint64 arg1, uint64 arg2) {
    PR_WARN("%s (arg1=%#lx, arg2=%#lx)\n", msg, arg1, arg2);
}