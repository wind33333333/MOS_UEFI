#include "percpu.h"
#include "pmm.h"
#include "printk.h"

/* =========================================================================
 * 0. 运行期常驻全局控制块（全子系统唯一全局实例，位于核心 .bss 不被 init 丢弃）
 * ========================================================================= */
pcpu_mgr_t g_pcpu;

uint64 alloc_percpu_get_base(void) {
    return g_pcpu.vaddr_base;
}

uint32 alloc_percpu_get_nr_cpus(void) {
    return g_pcpu.stats.nr_cpus;
}

/* 为指定逻辑 CPU 核心写入 IA32_GS_BASE（常驻 .text，兼容后续 AP 上线与热插拔） */
void alloc_percpu_setup_cpu_gs(uint32 cpu_id) {
    if (g_pcpu.state == PCPU_STATE_UNINIT || cpu_id >= g_pcpu.stats.nr_cpus) {
        return;
    }

    uint64 gs_base = pcpu_cpu_off_to_va(cpu_id, 0ULL);
    uint32 lo      = (uint32)(gs_base & 0xFFFFFFFFULL);
    uint32 hi      = (uint32)(gs_base >> 32);

    __asm__ __volatile__("wrmsr" :: "c"(GS_BASE_MSR), "a"(lo), "d"(hi) : "memory");
}

/* =========================================================================
 * 1. 位图检索与计数原语（64 位字级快速跳过，杜绝未定义移位）
 * ========================================================================= */

/*
 * 无分支 64 位汉明重量（SWAR 算法，不依赖硬件 POPCNT 指令）：
 * 用于 O(1) 统计位图掩码中置 1 的页数。
 */
static inline uint32 pcpu_popcount64(uint64 x) {
    x = x - ((x >> 1) & 0x5555555555555555ULL);
    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return (uint32)((x * 0x0101010101010101ULL) >> 56);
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

    uint32 res = (w << 6) + asm_tzcnt(inv);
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

    uint32 res = (w << 6) + asm_tzcnt(val);
    return (res < total_bits) ? res : total_bits;
}

/*
 * 在 [0, limit_bit) 内逆向查找最高位为 1 的下标，全 0 时返回 limit_bit。
 * 同时用于：
 *   1. 释放目录顶端对象时精确回退 high_water，恢复 O(1) Bump 快路径；
 *   2. 滞回回收时从高地址目录向低地址逆序定位含空页目录。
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

    return (w << 6) + (63U - asm_lzcnt(val));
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

    uint32 res = (w << 6) + asm_tzcnt(val);
    return (res < end) ? res : end;
}

/*
 * 单缓存行（64 B = 8 个 uint64）无分支判空：
 * 检查目录内第 pg 张 4 KB 页对应的 512 bit 是否全为 0。
 * 注：静态页前置保留位恒为 1，此处必定返回 FALSE，绝不会误入滞回缓冲或误回收 memblock 静态页。
 */
static inline boolean pcpu_page_is_empty(const uint64 *alloc_map, uint32 pg) {
    uint32 base = pg << 3;
    uint64 acc  = alloc_map[base + 0U] | alloc_map[base + 1U] |
                  alloc_map[base + 2U] | alloc_map[base + 3U] |
                  alloc_map[base + 4U] | alloc_map[base + 5U] |
                  alloc_map[base + 6U] | alloc_map[base + 7U];
    return (acc == 0ULL) ? TRUE : FALSE;
}

/* 前置声明：供 OOM 自救路径（位图页激活 / 数据页挂载）调用 */
static uint32 pcpu_reclaim_empty_pages_locked(uint32 target_empty,
                                              uint32 skip_dir,
                                              uint64 skip_pg_mask);

/* =========================================================================
 * 2. 纯动态目录双位图页懒激活与卸载（完全统一逻辑，零静态特判）
 * ========================================================================= */

static boolean pcpu_activate_dir(uint32 dir_idx) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];

    /*
     * 申请 2 张独立 4 KB order-0 页（走本核 PCP 快路径，分别存 alloc_map / bound_map）。
     * 若初次申请遇 OOM 且存在滞回缓冲空页，先排空滞回缓冲以释放 Buddy 页后再重试一次。
     */
    page_t *alloc_page = alloc_pages(0);
    if (alloc_page == NULL && g_pcpu.stats.empty_4k_pages > 0U) {
        if (pcpu_reclaim_empty_pages_locked(0U, dir_idx, 0ULL) > 0U) {
            alloc_page = alloc_pages(0);
        }
    }
    if (alloc_page == NULL) {
        return FALSE;
    }

    page_t *bound_page = alloc_pages(0);
    if (bound_page == NULL && g_pcpu.stats.empty_4k_pages > 0U) {
        if (pcpu_reclaim_empty_pages_locked(0U, dir_idx, 0ULL) > 0U) {
            bound_page = alloc_pages(0);
        }
    }
    if (bound_page == NULL) {
        free_pages(alloc_page);
        return FALSE;
    }

    uint64 *alloc_map = pa_to_va(page_to_pa(alloc_page));
    uint64 *bound_map = pa_to_va(page_to_pa(bound_page));
    asm_mem_set(alloc_map, 0, PCPU_PAGE_SIZE);
    asm_mem_set(bound_map, 0, PCPU_PAGE_SIZE);

    dir->alloc_map             = alloc_map;
    dir->bound_map             = bound_map;
    dir->populated_map         = 0ULL;
    dir->free_bits             = (uint16)PCPU_BMAP_BITS;
    dir->first_free            = 0U;
    dir->high_water            = 0U;
    dir->contig_hint           = (uint16)PCPU_BMAP_BITS;
    g_pcpu.empty_maps[dir_idx] = 0ULL;

    pcpu_mask_clear(g_pcpu.uninit_mask, dir_idx);
    pcpu_mask_clear(g_pcpu.empty_dir_mask, dir_idx);
    pcpu_mask_set(g_pcpu.avail_mask, dir_idx);
    g_pcpu.stats.active_dirs++;
    return TRUE;
}

/*
 * 卸载全空且不再持有任何滞回缓冲页的动态目录：
 * 调用方保证 dir->populated_map == 0ULL 且 g_pcpu.empty_maps[dir_idx] == 0ULL。
 */
static void pcpu_deactivate_dir(uint32 dir_idx) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];
    if (dir->alloc_map == NULL) {
        return;
    }

    uint64 alloc_phys = va_to_pa(dir->alloc_map);
    uint64 bound_phys = va_to_pa(dir->bound_map);

    dir->alloc_map             = NULL;
    dir->bound_map             = NULL;
    dir->populated_map         = 0ULL;
    dir->free_bits             = 0U;
    dir->first_free            = 0U;
    dir->high_water            = 0U;
    dir->contig_hint           = 0U;
    g_pcpu.empty_maps[dir_idx] = 0ULL;

    pcpu_mask_clear(g_pcpu.avail_mask, dir_idx);
    pcpu_mask_clear(g_pcpu.empty_dir_mask, dir_idx);
    pcpu_mask_set(g_pcpu.uninit_mask, dir_idx);
    g_pcpu.stats.active_dirs--;

    free_pages(pa_to_page(alloc_phys));
    free_pages(pa_to_page(bound_phys));
}

/* =========================================================================
 * 3. 纯 4 KB 数据页按需 NUMA 挂载（含 OOM 自救与原子回滚）及滞回批量回收
 * ========================================================================= */

static void pcpu_rollback_pages(uint32 dir_idx, uint64 rollback_mask,
                                uint32 partial_pg, uint32 partial_cpu_end) {
    uint64 dir_base_off = ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;
    uint32 cpu;

    /* 1. 回滚当前失败页上已经映射的部分 CPU 副本（UNMAP_FLAG_FREE_PHYS 自动刷 TLB 并释放物理页） */
    if (partial_cpu_end > 0U) {
        uint64 pg_off = dir_base_off + (((uint64)partial_pg) << PCPU_PAGE_SHIFT);
        for (cpu = 0U; cpu < partial_cpu_end; cpu++) {
            vm_unmap_range(&kernel_space, pcpu_cpu_off_to_va(cpu, pg_off),
                           PAGE_4K_SIZE, UNMAP_FLAG_FREE_PHYS);
        }
    }

    /* 2. 回滚本次调用中先前已全核挂载成功的整页 */
    while (rollback_mask != 0ULL) {
        uint32 pg = asm_tzcnt(rollback_mask);
        rollback_mask &= (rollback_mask - 1ULL);
        uint64 pg_off = dir_base_off + (((uint64)pg) << PCPU_PAGE_SHIFT);

        for (cpu = 0U; cpu < g_pcpu.stats.nr_cpus; cpu++) {
            vm_unmap_range(&kernel_space, pcpu_cpu_off_to_va(cpu, pg_off),
                           PAGE_4K_SIZE, UNMAP_FLAG_FREE_PHYS);
        }
        g_pcpu.stats.populated_4k_pages--;
    }
}

/* 批量解除空页映射 -> 全核 TLB Shootdown -> 批量归还 Buddy */
static void pcpu_unpopulate_pages(uint32 dir_idx, uint64 unmap_mask) {
    uint64 dir_base_off = ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;

    while (unmap_mask != 0ULL) {
        uint32 pg = asm_tzcnt(unmap_mask);
        unmap_mask &= (unmap_mask - 1ULL);
        uint64 pg_off = dir_base_off + (((uint64)pg) << PCPU_PAGE_SHIFT);
        uint32 cpu;

        for (cpu = 0U; cpu < g_pcpu.stats.nr_cpus; cpu++) {
            vm_unmap_range(&kernel_space, pcpu_cpu_off_to_va(cpu, pg_off),
                           PAGE_4K_SIZE, UNMAP_FLAG_FREE_PHYS);
        }

        g_pcpu.stats.populated_4k_pages--;
    }
}

/*
 * 空页滞回回收核心函数（调用方必须持有 g_pcpu.lock）：
 *   target_empty : 回收目标水位（如常规滞回传 PCPU_EMPTY_PAGES_LOW，OOM/收缩器传 0）
 *   skip_dir     : 需要保护的目录号（避免误卸载正在提交分配的目录；无保护时传 PCPU_DIR_COUNT）
 *   skip_pg_mask : 在 skip_dir 内禁止回收的页掩码（保护本次即将复用的目标页区间）
 * 策略：
 *   1. 按高地址目录 -> 低地址目录、高地址页 -> 低地址页的逆序回收，与“低地址优先分配”
 *      形成正交配合：尽可能保留低地址热页供后续秒级复用，同时优先排空并卸载高地址目录；
 *   2. 任意非 skip_dir 目录一旦全空且 populated_map 归零，立即卸载其双位图页归还 Buddy。
 */
static uint32 pcpu_reclaim_empty_pages_locked(uint32 target_empty,
                                              uint32 skip_dir,
                                              uint64 skip_pg_mask) {
    uint32 reclaimed_total = 0U;
    uint32 search_limit    = PCPU_DIR_COUNT;

    while (g_pcpu.stats.empty_4k_pages > target_empty && search_limit > 0U) {
        uint32 dir_idx = bitmap_find_prev_one(g_pcpu.empty_dir_mask, search_limit);
        if (dir_idx >= search_limit) {
            break;
        }
        search_limit = dir_idx;

        uint64 cand_mask = g_pcpu.empty_maps[dir_idx];
        if (dir_idx == skip_dir) {
            cand_mask &= (~skip_pg_mask);
        }
        if (cand_mask == 0ULL) {
            continue;
        }

        uint32 need       = g_pcpu.stats.empty_4k_pages - target_empty;
        uint64 unmap_mask = 0ULL;
        uint32 picked     = 0U;

        /* 目录内按高地址页优先挑选待回收空页 */
        while (cand_mask != 0ULL && picked < need) {
            uint32 pg  = 63U - asm_lzcnt(cand_mask);
            uint64 bit = 1ULL << pg;
            cand_mask  &= (~bit);
            unmap_mask |= bit;
            picked++;
        }

        if (unmap_mask != 0ULL) {
            pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];

            /* 先更新滞回缓冲与挂载掩码，再执行页表解除与物理页归还 */
            g_pcpu.empty_maps[dir_idx] &= (~unmap_mask);
            if (g_pcpu.empty_maps[dir_idx] == 0ULL) {
                pcpu_mask_clear(g_pcpu.empty_dir_mask, dir_idx);
            }

            dir->populated_map          &= (~unmap_mask);
            g_pcpu.stats.empty_4k_pages -= picked;
            reclaimed_total             += picked;

            pcpu_unpopulate_pages(dir_idx, unmap_mask);

            /*
             * 若该目录已全空、不再持有任何滞回缓冲页且非当前正在分配的目录，
             * 则懒卸载双位图页彻底归还 Buddy（静态尾目录因 free_bits 恒 < 32768 永不触发）。
             */
            if (dir_idx != skip_dir &&
                (uint32)dir->free_bits == PCPU_BMAP_BITS &&
                dir->populated_map == 0ULL) {
                pcpu_deactivate_dir(dir_idx);
            }
        }
    }

    return reclaimed_total;
}

/*
 * 按需为目录内 [pg_start, pg_end] 尚未挂载的 4 KB 页向各核本地 NUMA 批页并映射。
 * 特性：
 *   1. 若目标页位于滞回缓冲中，其 populated_map 对应位已为 1，此处直接零开销跳过；
 *   2. 若挂载途中发生 Buddy OOM，先回滚本次半成品页，排空其他滞回空页后最多自救重试 1 次；
 *   3. 不在此处做整页清零，改为仅在提交阶段对目标对象区间精确清零，避免冷页写放大。
 */
static boolean pcpu_populate_range(uint32 dir_idx, uint32 pg_start, uint32 pg_end) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];
    uint32  cnt           = (pg_end - pg_start) + 1U;
    uint64  range_mask    = (cnt >= 64U) ? (~0ULL) : (((1ULL << cnt) - 1ULL) << pg_start);
    boolean retried       = FALSE;

    for (;;) {
        uint64 missing_mask = range_mask & (~dir->populated_map);
        if (missing_mask == 0ULL) {
            return TRUE;
        }

        uint64  dir_base_off   = ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;
        uint64  newly_pop_mask = 0ULL;
        boolean failed         = FALSE;

        while (missing_mask != 0ULL) {
            uint32 pg = asm_tzcnt(missing_mask);
            missing_mask &= (missing_mask - 1ULL);
            uint64 pg_off = dir_base_off + (((uint64)pg) << PCPU_PAGE_SHIFT);
            uint32 cpu;

            for (cpu = 0U; cpu < g_pcpu.stats.nr_cpus; cpu++) {
                page_t *page = alloc_pages_node(0, cpu_lid_to_numa_lid(cpu));
                if (page == NULL) {
                    pcpu_rollback_pages(dir_idx, newly_pop_mask, pg, cpu);
                    failed = TRUE;
                    break;
                }

                uint64 phys  = page_to_pa(page);
                uint64 vaddr = pcpu_cpu_off_to_va(cpu, pg_off);
                if (vm_map_range(&kernel_space, vaddr, phys, PAGE_4K_SIZE,
                                 PAGE_KERNEL_DATA_RW | SW_FLAG_MAX_4K) != VM_SUCCESS) {
                    free_pages(page);
                    pcpu_rollback_pages(dir_idx, newly_pop_mask, pg, cpu);
                    failed = TRUE;
                    break;
                }
            }

            if (failed) {
                break;
            }

            newly_pop_mask |= (1ULL << pg);
            g_pcpu.stats.populated_4k_pages++;
        }

        if (!failed) {
            dir->populated_map |= newly_pop_mask;
            return TRUE;
        }

        /* 仅允许执行 1 次 OOM 滞回自救：排空非目标页的滞回缓冲后重试 */
        if (retried || g_pcpu.stats.empty_4k_pages == 0U) {
            return FALSE;
        }
        retried = TRUE;
        if (pcpu_reclaim_empty_pages_locked(0U, dir_idx, range_mask) == 0U) {
            return FALSE;
        }
    }
}

/* =========================================================================
 * 4. 单个 256 KB 目录内搜索与提交分配逻辑（不跨目录拼接）
 * ========================================================================= */

/*
 * 在已激活目录内查找满足对齐和长度要求的最低地址连续空闲位：
 * 找到返回 TRUE 并写出 *out_pos；找不到返回 FALSE（全扫后将 contig_hint 收紧至精确值）。
 */
static boolean pcpu_find_in_dir(pcpu_dir_entry_t *dir,
                                uint32 need_bits,
                                uint32 align_bits,
                                uint32 *out_pos) {
    if ((uint32)dir->free_bits < need_bits || (uint32)dir->contig_hint < need_bits) {
        return FALSE;
    }

    uint32 align_mask = align_bits - 1U;

    /* O(1) Bump 极速路径：高水位下方无空洞，直接按对齐推进，免访 4 KB alloc_map */
    if (dir->first_free == dir->high_water) {
        uint32 aligned_pos = ((uint32)dir->high_water + align_mask) & (~align_mask);
        if (aligned_pos + need_bits <= PCPU_BMAP_BITS) {
            *out_pos = aligned_pos;
            return TRUE;
        }
        return FALSE;
    }

    /* 低地址优先扫描：优先填充靠前碎片空洞，并顺带测量精确最大连续空洞 */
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

/* 在单个目录 dir_idx 的 alloc_pos 处执行 4 KB 按需挂载、对象精确清零、滞回消费与双位图提交 */
static boolean pcpu_commit_in_dir(uint32 dir_idx, uint32 alloc_pos, uint32 need_bits) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];

    uint32 end_bit_incl = alloc_pos + need_bits - 1U;
    uint32 pg_start     = alloc_pos >> PCPU_BITS_PER_PAGE_SHIFT;
    uint32 pg_end       = end_bit_incl >> PCPU_BITS_PER_PAGE_SHIFT;

    /* 第一步：保证跨及的 4 KB 物理页均已按本地 NUMA 挂载就绪（滞回空页直接命中复用） */
    if (!pcpu_populate_range(dir_idx, pg_start, pg_end)) {
        return FALSE;
    }

    /* 第二步：全核精确清零本次对象区间（兼顾新挂载页、滞回空页与复用空洞的全 0 语义） */
    uint64 obj_off   = (((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT) +
                       (((uint64)alloc_pos) << PCPU_MIN_ALLOC_SHIFT);
    uint64 obj_bytes = ((uint64)need_bits) << PCPU_MIN_ALLOC_SHIFT;
    uint32 cpu;
    for (cpu = 0U; cpu < g_pcpu.stats.nr_cpus; cpu++) {
        asm_mem_set((void *)pcpu_cpu_off_to_va(cpu, obj_off), 0, obj_bytes);
    }

    /* 第三步：提交双位图（alloc_map 置满区间，bound_map 仅置对象末位） */
    bitmap_set_range(dir->alloc_map, alloc_pos, need_bits);
    bitmap_set_bit(dir->bound_map, end_bit_incl);

    /* 第四步：若本次分配复用了滞回缓冲中的空页，将其从 empty_maps 中摘除并扣减统计 */
    uint32 pg_cnt      = (pg_end - pg_start) + 1U;
    uint64 range_mask  = (pg_cnt >= 64U) ? (~0ULL) : (((1ULL << pg_cnt) - 1ULL) << pg_start);
    uint64 reused_mask = g_pcpu.empty_maps[dir_idx] & range_mask;
    if (reused_mask != 0ULL) {
        g_pcpu.empty_maps[dir_idx]  &= (~reused_mask);
        g_pcpu.stats.empty_4k_pages -= pcpu_popcount64(reused_mask);
        if (g_pcpu.empty_maps[dir_idx] == 0ULL) {
            pcpu_mask_clear(g_pcpu.empty_dir_mask, dir_idx);
        }
    }

    /* 第五步：维护目录摘要游标 */
    dir->free_bits = (uint16)(dir->free_bits - (uint16)need_bits);
    if (alloc_pos + need_bits > (uint32)dir->high_water) {
        dir->high_water = (uint16)(alloc_pos + need_bits);
    }

    if (dir->free_bits == 0U) {
        dir->first_free  = (uint16)PCPU_BMAP_BITS;
        dir->contig_hint = 0U;
        pcpu_mask_clear(g_pcpu.avail_mask, dir_idx);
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

    g_pcpu.stats.total_alloc_bytes += obj_bytes;
    return TRUE;
}

/* 第一轮：低地址优先扫描所有已激活目录（包含静态尾目录与持有滞回空页的目录） */
static uint64 pcpu_try_active_dirs(uint32 need_bits, uint32 align_bits, boolean *out_oom) {
    uint32 dir_idx = 0U;

    while (dir_idx < PCPU_DIR_COUNT) {
        dir_idx = mask_find_next_one_range(g_pcpu.avail_mask, dir_idx, PCPU_DIR_COUNT);
        if (dir_idx >= PCPU_DIR_COUNT) {
            break;
        }

        uint32 alloc_pos = 0U;
        if (pcpu_find_in_dir(&g_pcpu.dirs[dir_idx], need_bits, align_bits, &alloc_pos)) {
            if (!pcpu_commit_in_dir(dir_idx, alloc_pos, need_bits)) {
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
 * 第二轮：所有已激活目录剩余空间均不足时，开辟最低地址新目录并从偏移 0 分配。
 * 注：偏移 0 天然满足任意 2 的幂对齐且 need_bits <= 4096 < 32768，无需再扫位图。
 */
static uint64 pcpu_try_uninit_dir(uint32 need_bits) {
    uint32 dir_idx = mask_find_next_one_range(g_pcpu.uninit_mask, 0U, PCPU_DIR_COUNT);
    if (dir_idx >= PCPU_DIR_COUNT) {
        return 0ULL; /* 128 MB 虚拟窗口全部耗尽 */
    }

    if (!pcpu_activate_dir(dir_idx)) {
        return 0ULL; /* Buddy 位图页 OOM */
    }

    if (!pcpu_commit_in_dir(dir_idx, 0U, need_bits)) {
        /* 物理数据页挂载失败：立即归还刚激活的 2 张位图页，确保零泄漏 */
        pcpu_deactivate_dir(dir_idx);
        return 0ULL;
    }

    return ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;
}

/* =========================================================================
 * 5. 对外动态分配、释放、主动收缩与统计接口
 * ========================================================================= */

void *alloc_percpu_align(uint64 size, uint64 align) {
    if (g_pcpu.state != PCPU_STATE_READY || size == 0ULL) {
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

    uint64 size_aligned = align_up(size, (uint64)PCPU_MIN_ALLOC_SIZE);
    if (size_aligned > (uint64)PCPU_MAX_ALLOC_SIZE) {
        return NULL;
    }

    uint32  need_bits  = (uint32)(size_aligned >> PCPU_MIN_ALLOC_SHIFT);
    uint32  align_bits = (uint32)(align >> PCPU_MIN_ALLOC_SHIFT);
    uint64  result_off = 0ULL;
    boolean oom        = FALSE;

    spin_lock(&g_pcpu.lock);

    result_off = pcpu_try_active_dirs(need_bits, align_bits, &oom);
    if (result_off == 0ULL && !oom) {
        result_off = pcpu_try_uninit_dir(need_bits);
    }

    spin_unlock(&g_pcpu.lock);
    return (void *)result_off;
}

void free_percpu(void *ptr) {
    if (ptr == NULL || g_pcpu.state != PCPU_STATE_READY) {
        return;
    }

    uint64 off = (uint64)ptr;

    /* 1. O(1) 基础合法性校验：越界、非 8 B 对齐、误释放静态区 */
    if (off >= PERCPU_WINDOW_SIZE || (off & ((uint64)PCPU_MIN_ALLOC_SIZE - 1ULL)) != 0ULL) {
        PR_ERROR("percpu: free invalid or unaligned ptr %#lx\n", off);
        return;
    }
    if (off < g_pcpu.stats.static_end_off) {
        PR_ERROR("percpu: attempt to free static percpu var off:%#lx end_off:%#lx\n",
                 off, g_pcpu.stats.static_end_off);
        return;
    }

    uint32 dir_idx   = (uint32)(off >> PCPU_BMAP_SPAN_SHIFT);
    uint32 bit_start = (uint32)((off & (uint64)PCPU_BMAP_SPAN_MASK) >> PCPU_MIN_ALLOC_SHIFT);

    spin_lock(&g_pcpu.lock);

    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];
    if (dir->alloc_map == NULL) {
        PR_ERROR("percpu: free in unactivated dir off:%#lx dir_idx:%u\n", off, dir_idx);
        spin_unlock(&g_pcpu.lock);
        return;
    }

    /* 2. 带外安全校验：拦截重复释放（Double-Free） */
    if (!bitmap_test_bit(dir->alloc_map, bit_start)) {
        PR_ERROR("percpu: double free detected off:%#lx bit_start:%u\n", off, bit_start);
        spin_unlock(&g_pcpu.lock);
        return;
    }

    /* 3. 带外安全校验：拦截指向对象内部的野指针（前一位已占但无结束边界标记） */
    if (bit_start > 0U &&
        bitmap_test_bit(dir->alloc_map, bit_start - 1U) &&
        !bitmap_test_bit(dir->bound_map, bit_start - 1U)) {
        PR_ERROR("percpu: interior wild pointer free detected off:%#lx bit_start:%u\n",
                 off, bit_start);
        spin_unlock(&g_pcpu.lock);
        return;
    }

    /* 4. O(1) 查本目录 bound_map 定位对象末位并精确还原长度 */
    uint32 bit_end_incl = bitmap_find_next_one(dir->bound_map, PCPU_BMAP_BITS, bit_start);
    if (bit_end_incl >= PCPU_BMAP_BITS) {
        PR_ERROR("percpu: bound_map corrupted off:%#lx bit_start:%u\n", off, bit_start);
        spin_unlock(&g_pcpu.lock);
        return;
    }

    uint32 bit_count = (bit_end_incl - bit_start) + 1U;

    /* 5. 清零双位图并维护空闲计数、精确高水位与可用掩码 */
    bitmap_clear_range(dir->alloc_map, bit_start, bit_count);
    bitmap_clear_bit(dir->bound_map, bit_end_incl);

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

    g_pcpu.stats.total_alloc_bytes -= (((uint64)bit_count) << PCPU_MIN_ALLOC_SHIFT);

    /*
     * 6. 单缓存行空页检测并登记入滞回缓冲：
     *    纯动态 4 KB 页全空后先挂入 empty_maps 暂缓解除映射，避免高频分配/释放抖动；
     *    静态尾共享页因前置静态位恒为 1，pcpu_page_is_empty 恒返回 FALSE，绝不误入缓冲。
     */
    uint32 pg_start         = bit_start >> PCPU_BITS_PER_PAGE_SHIFT;
    uint32 pg_end           = bit_end_incl >> PCPU_BITS_PER_PAGE_SHIFT;
    uint64 newly_empty_mask = 0ULL;
    uint32 pg;

    for (pg = pg_start; pg <= pg_end; pg++) {
        uint64 bit = 1ULL << pg;
        if ((dir->populated_map & bit) != 0ULL &&
            (g_pcpu.empty_maps[dir_idx] & bit) == 0ULL &&
            pcpu_page_is_empty(dir->alloc_map, pg)) {
            newly_empty_mask |= bit;
        }
    }

    if (newly_empty_mask != 0ULL) {
        g_pcpu.empty_maps[dir_idx] |= newly_empty_mask;
        pcpu_mask_set(g_pcpu.empty_dir_mask, dir_idx);
        g_pcpu.stats.empty_4k_pages += pcpu_popcount64(newly_empty_mask);
    }

    /*
     * 7. 滞回高水位触发批量回收：
     *    仅当全局空页数严格超过 PCPU_EMPTY_PAGES_HIGH 时，按高地址优先批量回收至
     *    PCPU_EMPTY_PAGES_LOW；回收过程中会自动卸载被排空的纯动态目录。
     */
    if (g_pcpu.stats.empty_4k_pages > PCPU_EMPTY_PAGES_HIGH) {
        pcpu_reclaim_empty_pages_locked(PCPU_EMPTY_PAGES_LOW, PCPU_DIR_COUNT, 0ULL);
    }

    /*
     * 8. 兜底空目录懒卸载：
     *    仅当目录全部 32768 bit 均为空闲且不再持有任何滞回缓冲页时才归还双位图页；
     *    若仍保留有滞回空页，目录保持激活以便后续热分配直接复用。
     */
    if ((uint32)dir->free_bits == PCPU_BMAP_BITS && dir->populated_map == 0ULL) {
        pcpu_deactivate_dir(dir_idx);
    }

    spin_unlock(&g_pcpu.lock);
}

uint32 alloc_percpu_reclaim(uint32 target_empty_pages) {
    if (g_pcpu.state != PCPU_STATE_READY) {
        return 0U;
    }

    spin_lock(&g_pcpu.lock);
    uint32 reclaimed = pcpu_reclaim_empty_pages_locked(target_empty_pages, PCPU_DIR_COUNT, 0ULL);
    spin_unlock(&g_pcpu.lock);
    return reclaimed;
}

void alloc_percpu_get_stats(pcpu_stats_t *out_stats) {
    if (out_stats == NULL) {
        return;
    }
    spin_lock(&g_pcpu.lock);
    *out_stats = g_pcpu.stats;
    spin_unlock(&g_pcpu.lock);
}