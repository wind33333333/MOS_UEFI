#include "percpu.h"
#include "pmm.h"
#include "printk.h"

/* =========================================================================
 * 0. 运行期常驻全局控制块（全子系统唯一实例，位于核心 .bss）
 * ========================================================================= */
pcpu_mgr_t g_pcpu;

/* 为指定逻辑 CPU 核心写入 IA32_GS_BASE（兼容后续 AP 上线与热插拔） */
void alloc_percpu_setup_cpu_gs(uint32 cpu_id) {
    if (cpu_id >= cpu_topo.nr_possible_cpus) {
        return;
    }

    uint64 gs_base = pcpu_cpu_off_to_va(cpu_id, 0ULL);
    uint32 lo      = (uint32)(gs_base & 0xFFFFFFFFULL);
    uint32 hi      = (uint32)(gs_base >> 32);

    __asm__ __volatile__("wrmsr" :: "c"(GS_BASE_MSR), "a"(lo), "d"(hi) : "memory");
}

/* =========================================================================
 * 1. 位图检索原语（64 位字级快速跳过，杜绝未定义移位）
 * ========================================================================= */

static uint32 bitmap_find_next_zero(const uint64 *map, uint32 total_bits, uint32 start) {
    if (start >= total_bits) return total_bits;

    uint32 w           = start >> 6;
    uint32 bit         = start & 63U;
    uint32 total_words = (total_bits + 63U) >> 6;
    uint64 inv         = (~map[w]) & (~0ULL << bit);

    while (inv == 0ULL) {
        w++;
        if (w >= total_words) return total_bits;
        inv = ~map[w];
    }

    uint32 res = (w << 6) + asm_tzcnt(inv);
    return (res < total_bits) ? res : total_bits;
}

static uint32 bitmap_find_next_one(const uint64 *map, uint32 total_bits, uint32 start) {
    if (start >= total_bits) return total_bits;

    uint32 w           = start >> 6;
    uint32 bit         = start & 63U;
    uint32 total_words = (total_bits + 63U) >> 6;
    uint64 val         = map[w] & (~0ULL << bit);

    while (val == 0ULL) {
        w++;
        if (w >= total_words) return total_bits;
        val = map[w];
    }

    uint32 res = (w << 6) + asm_tzcnt(val);
    return (res < total_bits) ? res : total_bits;
}

/* 在 [0, limit_bit) 内逆向查找最高置 1 位，全 0 返回 limit_bit */
static uint32 bitmap_find_prev_one(const uint64 *map, uint32 limit_bit) {
    if (limit_bit == 0U) return 0U;

    uint32 idx = limit_bit - 1U;
    uint32 w   = idx >> 6;
    uint32 bit = idx & 63U;
    uint64 val = map[w] & (~0ULL >> (63U - bit));

    while (val == 0ULL) {
        if (w == 0U) return limit_bit;
        w--;
        val = map[w];
    }

    return (w << 6) + (63U - asm_lzcnt(val));
}

/* 在 512 位目录摘要掩码 [start, end) 内查找下一个置 1 目录号，未找到返回 end */
static uint32 mask_find_next_one_range(const uint64 *mask, uint32 start, uint32 end) {
    if (start >= end) return end;

    uint32 w      = start >> 6;
    uint32 bit    = start & 63U;
    uint32 last_w = (end - 1U) >> 6;
    uint64 val    = mask[w] & (~0ULL << bit);

    while (val == 0ULL) {
        w++;
        if (w > last_w) return end;
        val = mask[w];
    }

    uint32 res = (w << 6) + asm_tzcnt(val);
    return (res < end) ? res : end;
}

/* 单缓存行（64 B = 8 个 uint64）无分支判空：静态页因前置保留位恒为 1 永不判空 */
static inline boolean pcpu_page_is_empty(const uint64 *alloc_map, uint32 pg) {
    uint32 base = pg << 3;
    uint64 acc  = alloc_map[base + 0U] | alloc_map[base + 1U] |
                  alloc_map[base + 2U] | alloc_map[base + 3U] |
                  alloc_map[base + 4U] | alloc_map[base + 5U] |
                  alloc_map[base + 6U] | alloc_map[base + 7U];
    return (acc == 0ULL) ? TRUE : FALSE;
}

static uint32 pcpu_reclaim_empty_pages_locked(uint32 target_empty,
                                              uint32 skip_dir,
                                              uint64 skip_pg_mask);

/* =========================================================================
 * 2. 统一目录双位图页激活与卸载（单次 order-1 连续 8 KB 分配，兼容 memblock/Buddy）
 * ========================================================================= */

boolean pcpu_activate_dir(uint32 dir_idx) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];

    /* 一次申请并清零连续 8 KB (order-1)：前 4 KB 存 alloc_map，后 4 KB 存 bound_map */
    uint64 bmap_phys = pmm_zalloc(1);
    if (bmap_phys == 0ULL && g_pcpu.empty_4k_pages > 0U) {
        if (pcpu_reclaim_empty_pages_locked(0U, dir_idx, 0ULL) > 0U) {
            bmap_phys = pmm_zalloc(1);
        }
    }
    if (bmap_phys == 0ULL) {
        return FALSE;
    }

    dir->bmap          = (uint64 *)pa_to_va(bmap_phys);
    dir->populated_map = 0ULL;
    dir->empty_map     = 0ULL;
    dir->free_bits     = (uint16)PCPU_BMAP_BITS;
    dir->first_free    = 0U;
    dir->high_water    = 0U;
    dir->contig_hint   = (uint16)PCPU_BMAP_BITS;

    pcpu_mask_clear(g_pcpu.uninit_mask, dir_idx);
    pcpu_mask_clear(g_pcpu.empty_dir_mask, dir_idx);
    pcpu_mask_set(g_pcpu.avail_mask, dir_idx);
    return TRUE;
}

/* 卸载全空且不再持有滞回缓冲页的纯动态目录，一次性归还 order-1 双位图页 */
static void pcpu_deactivate_dir(uint32 dir_idx) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];
    if (dir->bmap == NULL) {
        return;
    }

    uint64 bmap_phys = va_to_pa(dir->bmap);

    dir->bmap          = NULL;
    dir->populated_map = 0ULL;
    dir->empty_map     = 0ULL;
    dir->free_bits     = 0U;
    dir->first_free    = 0U;
    dir->high_water    = 0U;
    dir->contig_hint   = 0U;

    pcpu_mask_clear(g_pcpu.avail_mask, dir_idx);
    pcpu_mask_clear(g_pcpu.empty_dir_mask, dir_idx);
    pcpu_mask_set(g_pcpu.uninit_mask, dir_idx);

    pmm_free(bmap_phys, 1);
}

/* =========================================================================
 * 3. 纯 4 KB 数据页统一 NUMA 挂载（静态/动态共用）与滞回批量回收
 * ========================================================================= */

static void pcpu_rollback_pages(uint32 dir_idx, uint64 rollback_mask,
                                uint32 partial_pg, uint32 partial_cpu_end) {
    uint64 dir_base_off = ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;
    uint32 cpu;

    /* 1. 回滚当前失败页上已映射的部分 CPU 副本（VMM 内部统一调 pmm_free 释放物理页） */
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

        for (cpu = 0U; cpu < cpu_topo.nr_possible_cpus; cpu++) {
            vm_unmap_range(&kernel_space, pcpu_cpu_off_to_va(cpu, pg_off),
                           PAGE_4K_SIZE, UNMAP_FLAG_FREE_PHYS);
        }
    }
}

static void pcpu_unpopulate_pages(uint32 dir_idx, uint64 unmap_mask) {
    uint64 dir_base_off = ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;

    while (unmap_mask != 0ULL) {
        uint32 pg = asm_tzcnt(unmap_mask);
        unmap_mask &= (unmap_mask - 1ULL);
        uint64 pg_off = dir_base_off + (((uint64)pg) << PCPU_PAGE_SHIFT);

        for (uint32 cpu = 0U; cpu < cpu_topo.nr_possible_cpus; cpu++) {
            vm_unmap_range(&kernel_space, pcpu_cpu_off_to_va(cpu, pg_off),
                           PAGE_4K_SIZE, UNMAP_FLAG_FREE_PHYS);
        }
    }
}

/*
 * 空页滞回回收核心函数（调用方必须持有 g_pcpu.lock）：
 * 按“高地址目录 -> 低地址目录、高地址页 -> 低地址页”逆序回收，
 * 优先排空高地址目录，同时把低地址热页留给低地址优先分配零开销复用。
 */
static uint32 pcpu_reclaim_empty_pages_locked(uint32 target_empty,
                                              uint32 skip_dir,
                                              uint64 skip_pg_mask) {
    uint32 reclaimed_total = 0U;
    uint32 search_limit    = PCPU_DIR_COUNT;

    while (g_pcpu.empty_4k_pages > target_empty && search_limit > 0U) {
        uint32 dir_idx = bitmap_find_prev_one(g_pcpu.empty_dir_mask, search_limit);
        if (dir_idx >= search_limit) break;
        search_limit = dir_idx;

        pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];
        uint64 cand_mask      = dir->empty_map;
        if (dir_idx == skip_dir) {
            cand_mask &= (~skip_pg_mask);
        }
        if (cand_mask == 0ULL) continue;

        uint32 need       = g_pcpu.empty_4k_pages - target_empty;
        uint64 unmap_mask = 0ULL;
        uint32 picked     = 0U;

        while (cand_mask != 0ULL && picked < need) {
            uint32 pg  = 63U - asm_lzcnt(cand_mask);
            uint64 bit = 1ULL << pg;
            cand_mask  &= (~bit);
            unmap_mask |= bit;
            picked++;
        }

        if (unmap_mask != 0ULL) {
            dir->empty_map &= (~unmap_mask);
            if (dir->empty_map == 0ULL) {
                pcpu_mask_clear(g_pcpu.empty_dir_mask, dir_idx);
            }

            dir->populated_map    &= (~unmap_mask);
            g_pcpu.empty_4k_pages -= picked;
            reclaimed_total       += picked;

            pcpu_unpopulate_pages(dir_idx, unmap_mask);

            /* 仅当非当前保护目录、全空且不再持有任何滞回页时卸载双位图页 */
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
 * 统一 4 KB 页按需 NUMA 挂载引擎（静态区初始化与运行期动态分配共用）：
 *   is_static = TRUE  : 启动期静态页整页清零，不做滞回自救；
 *   is_static = FALSE : 动态页仅在提交时对目标对象精确清零，遇 OOM 自动排空滞回缓冲重试 1 次。
 */
boolean pcpu_populate_range(uint32 dir_idx, uint32 pg_start, uint32 pg_end, boolean is_static) {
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

            for (uint32 cpu = 0U; cpu < cpu_topo.nr_possible_cpus; cpu++) {
                uint64 phys = pmm_alloc_node(0, cpu_lid_to_numa_lid(cpu));
                if (phys == 0ULL) {
                    pcpu_rollback_pages(dir_idx, newly_pop_mask, pg, cpu);
                    failed = TRUE;
                    break;
                }

                if (is_static) {
                    asm_mem_set(pa_to_va(phys), 0, PCPU_PAGE_SIZE);
                }

                uint64 vaddr = pcpu_cpu_off_to_va(cpu, pg_off);
                if (vm_map_range(&kernel_space, vaddr, phys, PAGE_4K_SIZE, PCPU_PAGE_FLAGS) != VM_SUCCESS) {
                    pmm_free(phys, 0);
                    pcpu_rollback_pages(dir_idx, newly_pop_mask, pg, cpu);
                    failed = TRUE;
                    break;
                }
            }

            if (failed) break;
            newly_pop_mask |= (1ULL << pg);
        }

        if (!failed) {
            dir->populated_map |= newly_pop_mask;
            return TRUE;
        }

        if (is_static || retried || g_pcpu.empty_4k_pages == 0U) {
            return FALSE;
        }
        retried = TRUE;
        if (pcpu_reclaim_empty_pages_locked(0U, dir_idx, range_mask) == 0U) {
            return FALSE;
        }
    }
}

/* =========================================================================
 * 4. 单目录内搜索与提交分配逻辑
 * ========================================================================= */

static boolean pcpu_find_in_dir(pcpu_dir_entry_t *dir,
                                uint32 need_bits,
                                uint32 align_bits,
                                uint32 *out_pos) {
    if ((uint32)dir->free_bits < need_bits || (uint32)dir->contig_hint < need_bits) {
        return FALSE;
    }

    uint32 align_mask = align_bits - 1U;

    /* O(1) Bump 极速路径：高水位下方无空洞，免访 4 KB alloc_map */
    if (dir->first_free == dir->high_water) {
        uint32 aligned_pos = ((uint32)dir->high_water + align_mask) & (~align_mask);
        if (aligned_pos + need_bits <= PCPU_BMAP_BITS) {
            *out_pos = aligned_pos;
            return TRUE;
        }
        return FALSE;
    }

    const uint64 *alloc_map = PCPU_ALLOC_MAP(dir);
    uint32 pos     = (uint32)dir->first_free;
    uint32 max_run = 0U;

    while (pos < PCPU_BMAP_BITS) {
        uint32 run_start = bitmap_find_next_zero(alloc_map, PCPU_BMAP_BITS, pos);
        if (run_start >= PCPU_BMAP_BITS) break;

        uint32 run_end = bitmap_find_next_one(alloc_map, PCPU_BMAP_BITS, run_start);
        uint32 run_len = run_end - run_start;
        if (run_len > max_run) max_run = run_len;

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

static boolean pcpu_commit_in_dir(uint32 dir_idx, uint32 alloc_pos, uint32 need_bits) {
    pcpu_dir_entry_t *dir       = &g_pcpu.dirs[dir_idx];
    uint64           *alloc_map = PCPU_ALLOC_MAP(dir);
    uint64           *bound_map = PCPU_BOUND_MAP(dir);

    uint32 end_bit_incl = alloc_pos + need_bits - 1U;
    uint32 pg_start     = alloc_pos >> PCPU_BITS_PER_PAGE_SHIFT;
    uint32 pg_end       = end_bit_incl >> PCPU_BITS_PER_PAGE_SHIFT;

    /* 第一步：确保跨及的 4 KB 页已全核挂载（命中滞回空页直接零开销复用） */
    if (!pcpu_populate_range(dir_idx, pg_start, pg_end, FALSE)) {
        return FALSE;
    }

    /* 第二步：全核精确清零本次对象区间 */
    uint64 obj_off   = (((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT) +
                       (((uint64)alloc_pos) << PCPU_MIN_ALLOC_SHIFT);
    uint64 obj_bytes = ((uint64)need_bits) << PCPU_MIN_ALLOC_SHIFT;
    for (uint32 cpu = 0U; cpu < cpu_topo.nr_possible_cpus; cpu++) {
        asm_mem_set((void *)pcpu_cpu_off_to_va(cpu, obj_off), 0, obj_bytes);
    }

    /* 第三步：提交双位图 */
    bitmap_set_range(alloc_map, alloc_pos, need_bits);
    bitmap_set_bit(bound_map, end_bit_incl);

    /* 第四步：摘除本次分配复用的滞回缓冲空页 */
    uint32 pg_cnt      = (pg_end - pg_start) + 1U;
    uint64 range_mask  = (pg_cnt >= 64U) ? (~0ULL) : (((1ULL << pg_cnt) - 1ULL) << pg_start);
    uint64 reused_mask = dir->empty_map & range_mask;
    if (reused_mask != 0ULL) {
        dir->empty_map        &= (~reused_mask);
        g_pcpu.empty_4k_pages -= asm_popcnt(reused_mask);
        if (dir->empty_map == 0ULL) {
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
            dir->first_free = (uint16)bitmap_find_next_zero(alloc_map,
                                                            PCPU_BMAP_BITS,
                                                            alloc_pos + need_bits);
        }
        if (dir->first_free == dir->high_water) {
            dir->contig_hint = (uint16)(PCPU_BMAP_BITS - dir->high_water);
        } else if (dir->contig_hint > dir->free_bits) {
            dir->contig_hint = dir->free_bits;
        }
    }

    return TRUE;
}

static uint64 pcpu_try_active_dirs(uint32 need_bits, uint32 align_bits, boolean *out_oom) {
    uint32 dir_idx = 0U;

    while (dir_idx < PCPU_DIR_COUNT) {
        dir_idx = mask_find_next_one_range(g_pcpu.avail_mask, dir_idx, PCPU_DIR_COUNT);
        if (dir_idx >= PCPU_DIR_COUNT) break;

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

static uint64 pcpu_try_uninit_dir(uint32 need_bits) {
    uint32 dir_idx = mask_find_next_one_range(g_pcpu.uninit_mask, 0U, PCPU_DIR_COUNT);
    if (dir_idx >= PCPU_DIR_COUNT) return 0ULL;

    if (!pcpu_activate_dir(dir_idx)) return 0ULL;

    if (!pcpu_commit_in_dir(dir_idx, 0U, need_bits)) {
        pcpu_deactivate_dir(dir_idx);
        return 0ULL;
    }
    return ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;
}

/* =========================================================================
 * 5. 对外动态分配、释放与主动收缩接口
 * ========================================================================= */

void *alloc_percpu_align(uint64 size, uint64 align) {
    if (size == 0ULL) return NULL;

    if (align == 0ULL) align = (uint64)PCPU_MIN_ALLOC_SIZE;
    if ((align & (align - 1ULL)) != 0ULL || align > (uint64)PCPU_MAX_ALLOC_ALIGN) return NULL;
    if (align < (uint64)PCPU_MIN_ALLOC_SIZE) align = (uint64)PCPU_MIN_ALLOC_SIZE;

    uint64 size_aligned = align_up(size, (uint64)PCPU_MIN_ALLOC_SIZE);
    if (size_aligned > (uint64)PCPU_MAX_ALLOC_SIZE) return NULL;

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
    if (ptr == NULL) return;

    uint64 off = (uint64)ptr;
    if (off >= PERCPU_WINDOW_SIZE || (off & ((uint64)PCPU_MIN_ALLOC_SIZE - 1ULL)) != 0ULL) {
        PR_ERROR("percpu: free invalid or unaligned ptr %#lx\n", off);
        return;
    }
    if (off < (uint64)g_pcpu.static_end_off) {
        PR_ERROR("percpu: attempt to free static percpu var off:%#lx end_off:%#x\n",
                 off, g_pcpu.static_end_off);
        return;
    }

    uint32 dir_idx   = (uint32)(off >> PCPU_BMAP_SPAN_SHIFT);
    uint32 bit_start = (uint32)((off & (uint64)PCPU_BMAP_SPAN_MASK) >> PCPU_MIN_ALLOC_SHIFT);

    spin_lock(&g_pcpu.lock);

    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];
    if (dir->bmap == NULL) {
        PR_ERROR("percpu: free in unactivated dir off:%#lx dir_idx:%u\n", off, dir_idx);
        spin_unlock(&g_pcpu.lock);
        return;
    }

    uint64 *alloc_map = PCPU_ALLOC_MAP(dir);
    uint64 *bound_map = PCPU_BOUND_MAP(dir);

    /* 拦截重复释放（Double-Free） */
    if (!bitmap_test_bit(alloc_map, bit_start)) {
        PR_ERROR("percpu: double free detected off:%#lx bit_start:%u\n", off, bit_start);
        spin_unlock(&g_pcpu.lock);
        return;
    }

    /* 拦截指向对象内部的野指针 */
    if (bit_start > 0U &&
        bitmap_test_bit(alloc_map, bit_start - 1U) &&
        !bitmap_test_bit(bound_map, bit_start - 1U)) {
        PR_ERROR("percpu: interior wild pointer free detected off:%#lx bit_start:%u\n",
                 off, bit_start);
        spin_unlock(&g_pcpu.lock);
        return;
    }

    /* O(1) 查 bound_map 还原对象精确长度 */
    uint32 bit_end_incl = bitmap_find_next_one(bound_map, PCPU_BMAP_BITS, bit_start);
    if (bit_end_incl >= PCPU_BMAP_BITS) {
        PR_ERROR("percpu: bound_map corrupted off:%#lx bit_start:%u\n", off, bit_start);
        spin_unlock(&g_pcpu.lock);
        return;
    }

    uint32 bit_count = (bit_end_incl - bit_start) + 1U;

    bitmap_clear_range(alloc_map, bit_start, bit_count);
    bitmap_clear_bit(bound_map, bit_end_incl);

    dir->free_bits = (uint16)(dir->free_bits + (uint16)bit_count);
    if (bit_start < (uint32)dir->first_free) {
        dir->first_free = (uint16)bit_start;
    }
    if ((bit_end_incl + 1U) == (uint32)dir->high_water) {
        uint32 prev_one = bitmap_find_prev_one(alloc_map, bit_start);
        dir->high_water = (prev_one < bit_start) ? (uint16)(prev_one + 1U) : 0U;
    }
    dir->contig_hint = (dir->first_free == dir->high_water)
                           ? (uint16)(PCPU_BMAP_BITS - dir->high_water)
                           : dir->free_bits;
    pcpu_mask_set(g_pcpu.avail_mask, dir_idx);

    /* 单缓存行空页检测并登记入本目录滞回缓冲 */
    uint32 pg_start         = bit_start >> PCPU_BITS_PER_PAGE_SHIFT;
    uint32 pg_end           = bit_end_incl >> PCPU_BITS_PER_PAGE_SHIFT;
    uint64 newly_empty_mask = 0ULL;

    for (uint32 pg = pg_start; pg <= pg_end; pg++) {
        uint64 bit = 1ULL << pg;
        if ((dir->populated_map & bit) != 0ULL &&
            (dir->empty_map & bit) == 0ULL &&
            pcpu_page_is_empty(alloc_map, pg)) {
            newly_empty_mask |= bit;
        }
    }

    if (newly_empty_mask != 0ULL) {
        dir->empty_map |= newly_empty_mask;
        pcpu_mask_set(g_pcpu.empty_dir_mask, dir_idx);
        g_pcpu.empty_4k_pages += asm_popcnt(newly_empty_mask);
    }

    /* 超过滞回高水位时，按高地址优先批量回收至低水位 */
    if (g_pcpu.empty_4k_pages > PCPU_EMPTY_PAGES_HIGH) {
        pcpu_reclaim_empty_pages_locked(PCPU_EMPTY_PAGES_LOW, PCPU_DIR_COUNT, 0ULL);
    }

    /* 目录全空且不再持有滞回缓冲页时懒卸载双位图页 */
    if ((uint32)dir->free_bits == PCPU_BMAP_BITS && dir->populated_map == 0ULL) {
        pcpu_deactivate_dir(dir_idx);
    }

    spin_unlock(&g_pcpu.lock);
}

uint32 alloc_percpu_reclaim(uint32 target_empty_pages) {
    spin_lock(&g_pcpu.lock);
    uint32 reclaimed = pcpu_reclaim_empty_pages_locked(target_empty_pages, PCPU_DIR_COUNT, 0ULL);
    spin_unlock(&g_pcpu.lock);
    return reclaimed;
}