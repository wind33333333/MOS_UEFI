#include "percpu.h"
#include "pmm.h"
#include "printk.h"

/* =========================================================================
 * 0. 运行期常驻全局控制块（全子系统唯一实例，位于核心 .bss）
 * ========================================================================= */

/** Per-CPU 子系统全局控制块，启动清零 .bss 后所有字段天然处于未激活初态 */
pcpu_mgr_t g_pcpu;

/** 动态分配可参与扫描与回收的最低目录号（跳过被静态区 100% 占满的前置目录） */
#define PCPU_FIRST_DYN_DIR (PCPU_STATIC_END_OFF >> PCPU_BMAP_SPAN_SHIFT)

/**
 * @brief 为指定逻辑 CPU 核心写入 IA32_GS_BASE MSR 寄存器
 *
 * 将该核的 Per-CPU 私有窗口起始虚拟地址写入 GS_BASE_MSR，
 * 随后内核即可通过 %gs:offset 单指令零偏移换算访问本核 Per-CPU 变量。
 * 兼容后续 AP 多核上线与 CPU 热插拔场景。
 *
 * @param cpu_id 目标逻辑 CPU 编号（须小于 cpu_topo.nr_possible_cpus）
 */
void alloc_percpu_setup_cpu_gs(uint32 cpu_id) {
    if (cpu_id >= cpu_topo.nr_possible_cpus) {
        return;
    }

    uint64 gs_base = pcpu_cpu_off_to_va(cpu_id, 0ULL);
    uint32 lo      = (uint32)(gs_base & 0xFFFFFFFFULL); /* MSR 低 32 位写入 EAX */
    uint32 hi      = (uint32)(gs_base >> 32);           /* MSR 高 32 位写入 EDX */

    __asm__ __volatile__("wrmsr" :: "c"(GS_BASE_MSR), "a"(lo), "d"(hi) : "memory");
}

/* =========================================================================
 * 1. 位图检索原语（64 位字级快速跳过，杜绝未定义移位）
 * ========================================================================= */

/**
 * @brief 在位图区间 [start, total_bits) 内查找下一个值为 0（空闲）的位下标
 *
 * 算法原理：
 *   以 64 位（uint64）为单位整字扫描，通过按位取反将“找 0”转化为“找 1”，
 *   结合硬件指令 asm_tzcnt 实现单指令定位，避免低效的逐位遍历。
 *
 * @param map        位图数组基址（按 uint64 组织）
 * @param total_bits 位图总有效位数
 * @param start      起始查找位下标（包含）
 * @return uint32    找到则返回对应位下标；若区间内全为 1（无空闲位）则返回 total_bits
 */
static uint32 bitmap_find_next_zero(const uint64 *map, uint32 total_bits, uint32 start) {
    /* 1. 边界保护：起始位置已越界，直接返回 total_bits 表示未找到 */
    if (start >= total_bits) {
        return total_bits;
    }

    /* 2. 坐标拆分：将线性位下标转换为“第 w 个 64 位字 + 字内偏移 bit (0..63)” */
    uint32 w           = start >> 6;              /* start / 64 */
    uint32 bit         = start & 63U;             /* start % 64 */
    uint32 total_words = (total_bits + 63U) >> 6; /* 向上取整计算位图总 uint64 字数 */

    /*
     * 3. 构造首字搜索掩码：
     *    - (~map[w])        : 按位取反，使原位图中的 0（空闲位）变为 1，1（已占）变为 0；
     *    - (~0ULL << bit)   : 屏蔽 [0, bit - 1] 低位（保留 [bit, 63]），忽略 start 之前的位；
     *      注：bit 恒在 [0, 63] 内，绝不会触发 64 位移位未定义行为。
     */
    uint64 inv = (~map[w]) & (~0ULL << bit);

    /* 4. 整字快进：若当前字从 bit 起全满（取反后为 0），直接跳过整整 64 位继续查下一个字 */
    while (inv == 0ULL) {
        w++;
        if (w >= total_words) {
            return total_bits; /* 全部字均已扫描完毕且无空闲位 */
        }
        /* 后续完整字无需屏蔽低位，直接整字取反 */
        inv = ~map[w];
    }

    /*
     * 5. 硬件指令精确定位并防尾字越界：
     *    - asm_tzcnt(inv) 统计最低位 1 之前的 0 个数，即原字中首个 0 位的字内下标；
     *    - 若 total_bits 非 64 整数倍，末尾 uint64 高位可能存在填充 0，需截断为 total_bits。
     */
    uint32 res = (w << 6) + asm_tzcnt(inv);
    return (res < total_bits) ? res : total_bits;
}

/**
 * @brief 在位图区间 [start, total_bits) 内查找下一个值为 1 的位下标
 *
 * 主要用于两处场景：
 *   1. 在 alloc_map 中定位当前连续空闲段的结束边界（即首个已占用位）；
 *   2. 在 bound_map 中 O(1) 定位对象结束边界位，免除额外对象头存储长度。
 *
 * @param map        位图数组基址（按 uint64 组织）
 * @param total_bits 位图总有效位数
 * @param start      起始查找位下标（包含）
 * @return uint32    找到则返回对应位下标；若区间内全为 0 则返回 total_bits
 */
static uint32 bitmap_find_next_one(const uint64 *map, uint32 total_bits, uint32 start) {
    /* 1. 边界保护：起始位置越界直接返回哨兵值 total_bits */
    if (start >= total_bits) return total_bits;

    /* 2. 坐标拆分并构造首字掩码：屏蔽 [0, bit - 1]，仅保留 [bit, 63] */
    uint32 w           = start >> 6;
    uint32 bit         = start & 63U;
    uint32 total_words = (total_bits + 63U) >> 6;
    uint64 val         = map[w] & (~0ULL << bit);

    /* 3. 整字快进：当前字无置 1 位时直接跳过 64 位 */
    while (val == 0ULL) {
        w++;
        if (w >= total_words) return total_bits;
        val = map[w];
    }

    /* 4. 利用尾部零计数指令定位最低置 1 位，并对尾字做上界截断 */
    uint32 res = (w << 6) + asm_tzcnt(val);
    return (res < total_bits) ? res : total_bits;
}

/**
 * @brief 在位图区间 [0, limit_bit) 内逆向查找最高（最靠右）的置 1 位下标
 *
 * 专用于 free_percpu() 恰好释放掉紧贴 high_water 顶部的对象时，
 * 逆向精确回退 high_water 游标，使目录能够重新恢复 O(1) Bump 快路径或判空回收。
 *
 * @param map       位图数组基址（按 uint64 组织）
 * @param limit_bit 查找上界（不包含，有效查找区间为 [0, limit_bit - 1]）
 * @return uint32   找到则返回最高置 1 位下标；若区间内全为 0 则返回 limit_bit
 */
static uint32 bitmap_find_prev_one(const uint64 *map, uint32 limit_bit) {
    /* 空区间直接返回 0 */
    if (limit_bit == 0U) return 0U;

    /* 1. 定位闭区间末尾位 idx = limit_bit - 1，屏蔽 [bit + 1, 63] 高位 */
    uint32 idx = limit_bit - 1U;
    uint32 w   = idx >> 6;
    uint32 bit = idx & 63U;
    /* (~0ULL >> (63 - bit)) 保留低 [0, bit] 位，shift 范围 [0, 63] 安全无 UB */
    uint64 val = map[w] & (~0ULL >> (63U - bit));

    /* 2. 向低地址整字回退，直到找到含置 1 位的字或退至字 0 */
    while (val == 0ULL) {
        if (w == 0U) return limit_bit;
        w--;
        val = map[w];
    }

    /* 3. 利用前导零计数指令定位最高置 1 位：字内下标 = 63 - lzcnt(val) */
    return (w << 6) + (63U - asm_lzcnt(val));
}

/**
 * @brief 无分支判断目录内第 pg 张 4 KB 数据页是否全空
 *
 * 几何依据：
 *   每张 4 KB 页对应 512 bit = 8 个连续 uint64 = 64 字节（恰好 1 条缓存行）。
 *   将这 8 个 uint64 做按位或归约，结果为 0 即整页无任何活跃对象。
 *   静态区所在的页因前置静态位永久置 1，此函数永不误判为空。
 *
 * @param alloc_map 目录占用位图基址
 * @param pg        目录内页号（0 .. 63）
 * @return boolean  全空返回 TRUE，否则返回 FALSE
 */
static inline boolean pcpu_page_is_empty(const uint64 *alloc_map, uint32 pg) {
    uint32 base = pg << 3; /* pg * 8：该页在 alloc_map 中的起始 uint64 下标 */
    uint64 acc  = alloc_map[base + 0U] | alloc_map[base + 1U] |
                  alloc_map[base + 2U] | alloc_map[base + 3U] |
                  alloc_map[base + 4U] | alloc_map[base + 5U] |
                  alloc_map[base + 6U] | alloc_map[base + 7U];
    return (acc == 0ULL) ? TRUE : FALSE;
}

/* 前置声明：供 pcpu_activate_dir 与 pcpu_populate_range 在 OOM 时触发自救回收 */
static uint32 pcpu_reclaim_empty_pages_locked(uint32 target_empty,
                                              uint32 skip_dir,
                                              uint64 skip_pg_mask);

/* =========================================================================
 * 2. 统一目录双位图页激活与卸载（单次 order-1 连续 8 KB 分配）
 * ========================================================================= */

/**
 * @brief 激活指定目录：分配清零 8 KB 连续双位图页并初始化目录元数据
 *
 * 内存策略：
 *   - 一次性向 PMM 申请 order-1（8 KB）已清零物理块：前 4 KB 作 alloc_map，后 4 KB 作 bound_map；
 *   - 若首次申请 OOM 且系统存在滞回缓冲空页，自动触发零水位紧急回收后重试一次。
 *
 * 调用前置条件：
 *   - 引导期单核调用（percpu_static_init），或运行期已持有 g_pcpu.lock。
 *
 * @param dir_idx 目标一级目录号（0 .. PCPU_DIR_COUNT - 1）
 * @return boolean 激活成功返回 TRUE，物理内存彻底耗尽返回 FALSE
 */
boolean pcpu_activate_dir(uint32 dir_idx) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];

    /* 1. 申请并清零连续 8 KB (order-1)：前 4 KB 存 alloc_map，后 4 KB 存 bound_map */
    uint64 bmap_phys = pmm_zalloc(1);
    if (bmap_phys == 0ULL && g_pcpu.empty_4k_pages > 0U) {
        /* OOM 自救：将其他目录滞回空页全部归还 PMM 后重试（保护当前 dir_idx） */
        if (pcpu_reclaim_empty_pages_locked(0U, dir_idx, 0ULL) > 0U) {
            bmap_phys = pmm_zalloc(1);
        }
    }
    if (bmap_phys == 0ULL) {
        return FALSE;
    }

    /* 2. 初始化目录项元数据：全空状态，支持首次分配直接走 O(1) Bump 快路径 */
    dir->bmap          = (uint64 *)pa_to_va(bmap_phys);
    dir->populated_map = 0ULL;
    dir->empty_map     = 0ULL;
    dir->free_bits     = (uint16)PCPU_BMAP_BITS;
    dir->first_free    = 0U;
    dir->high_water    = 0U;
    dir->contig_hint   = (uint16)PCPU_BMAP_BITS;

    /* 3. 推高活跃目录扫描上界 max_active_dir */
    if (dir_idx + 1U > g_pcpu.max_active_dir) {
        g_pcpu.max_active_dir = dir_idx + 1U;
    }
    return TRUE;
}

/**
 * @brief 卸载全空且不再持有滞回缓冲页的纯动态目录，释放 8 KB 双位图页
 *
 * 若卸载的恰好是最高活跃目录，会向左回退 max_active_dir 跳过连续空洞，
 * 保持后续分配扫描与空页回收的遍历区间尽可能紧凑。
 *
 * 调用前置条件：已持有 g_pcpu.lock，且该目录无任何存活对象与已挂载物理页。
 *
 * @param dir_idx 待卸载的目录号
 */
static void pcpu_deactivate_dir(uint32 dir_idx) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];
    if (dir->bmap == NULL) {
        return;
    }

    uint64 bmap_phys = va_to_pa(dir->bmap);

    /* 1. 清空目录项全部元数据，标记为未激活态 */
    dir->bmap          = NULL;
    dir->populated_map = 0ULL;
    dir->empty_map     = 0ULL;
    dir->free_bits     = 0U;
    dir->first_free    = 0U;
    dir->high_water    = 0U;
    dir->contig_hint   = 0U;

    /* 2. 若卸载的是最高活跃目录，向左精确回退 max_active_dir 至最后一个非空活跃目录 */
    if (dir_idx + 1U == g_pcpu.max_active_dir) {
        uint32 start_dir = PCPU_FIRST_DYN_DIR;
        uint32 limit     = dir_idx;
        while (limit > start_dir && g_pcpu.dirs[limit - 1U].bmap == NULL) {
            limit--;
        }
        g_pcpu.max_active_dir = limit;
    }

    /* 3. 将连续 8 KB (order-1) 位图页归还 PMM */
    pmm_free(bmap_phys, 1);
}

/* =========================================================================
 * 3. 纯 4 KB 数据页统一 NUMA 挂载（静态/动态共用）与连续段合并解映射
 * ========================================================================= */

/**
 * @brief 批量解除目录内指定页集合的全核页表映射并释放物理页
 *
 * 连续段合并优化：
 *   利用 asm_tzcnt 将 unmap_mask 中相邻的置 1 位合并为单个连续虚拟地址区间 [pg_start, pg_start + run_len)，
 *   以整段为单位调用 vm_unmap_range(..., UNMAP_FLAG_FREE_PHYS)，充分触发 VMM 的 TLB 批量刷新优化。
 *
 * @param dir_idx    目标目录号
 * @param unmap_mask 64-bit 待解映射页掩码（bit[pg] == 1 表示释放第 pg 页）
 */
static void pcpu_unpopulate_pages(uint32 dir_idx, uint64 unmap_mask) {
    uint64 dir_base_off = ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;

    while (unmap_mask != 0ULL) {
        /* 1. 提取当前最低的连续置 1 位段 [pg_start, pg_start + run_len) */
        uint32 pg_start = asm_tzcnt(unmap_mask);
        uint64 shifted  = unmap_mask >> pg_start;
        /* 若右移后全 1，说明从 pg_start 一直延续到 bit 63；否则取反找首个 0 即连续 1 长度 */
        uint32 run_len  = (shifted == ~0ULL) ? (64U - pg_start) : asm_tzcnt(~shifted);
        uint64 run_mask = (run_len >= 64U) ? (~0ULL) : (((1ULL << run_len) - 1ULL) << pg_start);
        unmap_mask &= (~run_mask);

        /* 2. 对所有逻辑 CPU 同步执行整段解映射并回收物理页帧 */
        uint64 pg_off = dir_base_off + (((uint64)pg_start) << PCPU_PAGE_SHIFT);
        uint64 bytes  = ((uint64)run_len) << PCPU_PAGE_SHIFT;
        for (uint32 cpu = 0U; cpu < cpu_topo.nr_possible_cpus; cpu++) {
            vm_unmap_range(&kernel_space, pcpu_cpu_off_to_va(cpu, pg_off),
                           bytes, UNMAP_FLAG_FREE_PHYS);
        }
    }
}

/**
 * @brief 事务回滚：清理 pcpu_populate_range() 中途失败时已部分映射的物理页
 *
 * 保证页挂载操作满足全有或全无（All-or-Nothing）语义，杜绝物理页与页表泄漏。
 *
 * @param dir_idx         目标目录号
 * @param rollback_mask   本轮此前已全核挂载成功的整页掩码
 * @param partial_pg      当前失败页的目录内页号
 * @param partial_cpu_end 当前失败页已成功映射的 CPU 数量（[0, partial_cpu_end) 需回滚）
 */
static void pcpu_rollback_pages(uint32 dir_idx, uint64 rollback_mask,
                                uint32 partial_pg, uint32 partial_cpu_end) {
    /* 1. 回滚当前失败页上已映射的 [0, partial_cpu_end) 部分 CPU 副本 */
    if (partial_cpu_end > 0U) {
        uint64 pg_off = (((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT) +
                        (((uint64)partial_pg) << PCPU_PAGE_SHIFT);
        for (uint32 cpu = 0U; cpu < partial_cpu_end; cpu++) {
            vm_unmap_range(&kernel_space, pcpu_cpu_off_to_va(cpu, pg_off),
                           PAGE_4K_SIZE, UNMAP_FLAG_FREE_PHYS);
        }
    }

    /* 2. 复用连续段合并解映射，一次性回滚本轮已全核挂载成功的整页 */
    if (rollback_mask != 0ULL) {
        pcpu_unpopulate_pages(dir_idx, rollback_mask);
    }
}

/**
 * @brief 空页滞回回收核心函数：按高地址优先批量回收滞回空页至目标水位
 *
 * 回收策略：
 *   1. 目录级逆序：从 max_active_dir - 1 向 PCPU_FIRST_DYN_DIR 扫描，优先排空高地址目录；
 *   2. 页级逆序：目录内通过 63 - asm_lzcnt(cand_mask) 优先回收高地址页；
 *   3. 保护机制：通过 skip_dir 与 skip_pg_mask 防止 OOM 自救时误拆当前正在分配的目录或目标页；
 *   4. 顺势卸载：若高地址目录回收后全空且不再持有任何物理页，直接卸载其 8 KB 双位图页。
 *
 * 调用前置条件：调用方必须已持有 g_pcpu.lock。
 *
 * @param target_empty 回收目标水位（单核口径空页数，0 表示全部清空）
 * @param skip_dir     受保护的目录号（无保护目录时传 PCPU_DIR_COUNT）
 * @param skip_pg_mask skip_dir 目录内禁止回收的页掩码
 * @return uint32      本次实际回收的单核口径 4 KB 空页数
 */
static uint32 pcpu_reclaim_empty_pages_locked(uint32 target_empty,
                                              uint32 skip_dir,
                                              uint64 skip_pg_mask) {
    uint32 reclaimed_total = 0U;
    uint32 start_dir       = PCPU_FIRST_DYN_DIR;
    uint32 cursor          = g_pcpu.max_active_dir;

    /* 逆序扫描 [start_dir, max_active_dir)，直至空页数降至 target_empty 以下 */
    while (g_pcpu.empty_4k_pages > target_empty && cursor > start_dir) {
        uint32 dir_idx = --cursor;
        pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];

        /* 跳过未激活目录或不含滞回空页的目录 */
        if (dir->bmap == NULL || dir->empty_map == 0ULL) {
            continue;
        }

        /* 屏蔽当前分配路径正在保护的目标页，避免刚要复用的页被拆掉 */
        uint64 cand_mask = dir->empty_map;
        if (dir_idx == skip_dir) {
            cand_mask &= (~skip_pg_mask);
        }
        if (cand_mask == 0ULL) continue;

        uint32 need       = g_pcpu.empty_4k_pages - target_empty;
        uint64 unmap_mask = 0ULL;
        uint32 picked     = 0U;

        /* 目录内按高地址页优先挑选待回收空页（63 - lzcnt 定位最高置 1 位） */
        while (cand_mask != 0ULL && picked < need) {
            uint32 pg  = 63U - asm_lzcnt(cand_mask);
            uint64 bit = 1ULL << pg;
            cand_mask  &= (~bit);
            unmap_mask |= bit;
            picked++;
        }

        if (unmap_mask != 0ULL) {
            /* 1. 先更新目录位掩码与全局计数，再执行全核解映射 */
            dir->empty_map        &= (~unmap_mask);
            dir->populated_map    &= (~unmap_mask);
            g_pcpu.empty_4k_pages -= picked;
            reclaimed_total       += picked;

            pcpu_unpopulate_pages(dir_idx, unmap_mask);

            /* 2. 非保护目录若已完全空置且无任何已映射页，立即懒卸载双位图页 */
            if (dir_idx != skip_dir &&
                (uint32)dir->free_bits == PCPU_BMAP_BITS &&
                dir->populated_map == 0ULL) {
                pcpu_deactivate_dir(dir_idx);
            }
        }
    }

    return reclaimed_total;
}

/**
 * @brief 统一 4 KB 数据页按需 NUMA 挂载引擎（静态区初始化与运行期动态分配共用）
 *
 * 执行流程：
 *   1. 根据 populated_map 计算缺失页掩码 missing_mask，已挂载页（含滞回空页）零开销跳过；
 *   2. 对每个缺失页，按各逻辑 CPU 所属 NUMA 节点就近分配 4 KB 物理页并映射（禁用大页合并）；
 *   3. 任意 CPU 分配或映射失败时立即事务回滚；
 *   4. 若运行期遇 OOM 且存在可回收的滞回空页，执行一次紧急自救回收（保护本区间）后重试。
 *
 * @param dir_idx  目标目录号
 * @param pg_start 起始页号（目录内 0 .. 63，包含）
 * @param pg_end   结束页号（目录内 0 .. 63，包含，须满足 pg_end >= pg_start）
 * @return boolean 区间内全部页均挂载成功返回 TRUE，彻底 OOM 返回 FALSE
 */
boolean pcpu_populate_range(uint32 dir_idx, uint32 pg_start, uint32 pg_end) {
    pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];
    uint32  cnt           = (pg_end - pg_start) + 1U;
    uint64  range_mask    = (cnt >= 64U) ? (~0ULL) : (((1ULL << cnt) - 1ULL) << pg_start);
    boolean retried       = FALSE;

    for (;;) {
        /* 仅筛选尚未挂载的缺失页；命中已挂载页（包括滞回空页）直接返回 TRUE */
        uint64 missing_mask = range_mask & (~dir->populated_map);
        if (missing_mask == 0ULL) {
            return TRUE;
        }

        uint64  dir_base_off   = ((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT;
        uint64  newly_pop_mask = 0ULL;
        boolean failed         = FALSE;

        /* 逐个遍历缺失页（missing_mask &= missing_mask - 1 清除最低置 1 位） */
        while (missing_mask != 0ULL) {
            uint32 pg = asm_tzcnt(missing_mask);
            missing_mask &= (missing_mask - 1ULL);
            uint64 pg_off = dir_base_off + (((uint64)pg) << PCPU_PAGE_SHIFT);

            /* 为每个可能上线的逻辑 CPU 在其本地 NUMA 节点分配 4 KB 物理页并建立内核映射 */
            for (uint32 cpu = 0U; cpu < cpu_topo.nr_possible_cpus; cpu++) {
                uint64 phys = pmm_alloc_node(0, cpu_lid_to_numa_lid(cpu));
                if (phys == 0ULL) {
                    pcpu_rollback_pages(dir_idx, newly_pop_mask, pg, cpu);
                    failed = TRUE;
                    break;
                }

                uint64 vaddr = pcpu_cpu_off_to_va(cpu, pg_off);
                /* SW_FLAG_MAX_4K 强制 4 KB 粒度映射，保证后续任意单页可独立解映射回收 */
                if (vm_map_range(&kernel_space, vaddr, phys, PAGE_4K_SIZE, PAGE_KERNEL_DATA_RW | SW_FLAG_MAX_4K) != VM_SUCCESS) {
                    pmm_free(phys, 0);
                    pcpu_rollback_pages(dir_idx, newly_pop_mask, pg, cpu);
                    failed = TRUE;
                    break;
                }
            }

            if (failed) break;
            newly_pop_mask |= (1ULL << pg);
        }

        /* 全部缺失页挂载成功：一次性合并更新 populated_map */
        if (!failed) {
            dir->populated_map |= newly_pop_mask;
            return TRUE;
        }

        /* 失败后若已重试过或无可回收的滞回空页，宣告彻底 OOM */
        if (retried || g_pcpu.empty_4k_pages == 0U) {
            return FALSE;
        }

        /* 仅触发一次 OOM 自救回收：回收其他滞回空页（同时保护当前 range_mask）后重试 */
        retried = TRUE;
        if (pcpu_reclaim_empty_pages_locked(0U, dir_idx, range_mask) == 0U) {
            return FALSE;
        }
    }
}

/* =========================================================================
 * 4. 单目录内搜索与提交分配逻辑
 * ========================================================================= */

/**
 * @brief 在单个已激活目录内查找满足尺寸与对齐要求的连续空闲位区间
 *
 * 三级加速机制：
 *   1. 元数据零访存剪枝：free_bits 或 contig_hint 小于 need_bits 时直接跳过，不碰 4 KB alloc_map；
 *   2. O(1) Bump 极速路径：first_free == high_water 说明下方无碎片空洞，直接从 high_water 对齐推进；
 *   3. 位图空洞扫描 + 惰性校准：扫描失败时顺手用实测最大连续空洞 max_run 收紧 contig_hint。
 *
 * @param dir        目标已激活目录项指针
 * @param need_bits  所需连续 8 B 槽位数
 * @param align_bits 所需对齐粒度（按 8 B 槽位计，必为 2 的幂）
 * @param out_pos    [输出] 成功时写入分配起始位下标
 * @return boolean   找到合适空间返回 TRUE，空间不足返回 FALSE
 */
static boolean pcpu_find_in_dir(pcpu_dir_entry_t *dir, uint32 need_bits, uint32 align_bits, uint32 *out_pos) {
    /* 1. 零访存快速剪枝：剩余总空闲量或最大连续空闲上界不足，直接淘汰该目录 */
    if ((uint32)dir->free_bits < need_bits || (uint32)dir->contig_hint < need_bits) {
        return FALSE;
    }

    /* 2 的幂对齐掩码：align_bits - 1（例如 align_bits=8 -> mask=0b111） */
    uint32 align_mask = align_bits - 1U;

    /* 2. O(1) Bump 极速路径：高水位下方无空洞，免访 4 KB alloc_map，直接向上对齐分配 */
    if (dir->first_free == dir->high_water) {
        uint32 aligned_pos = ((uint32)dir->high_water + align_mask) & (~align_mask);
        if (aligned_pos + need_bits <= PCPU_BMAP_BITS) {
            *out_pos = aligned_pos;
            return TRUE;
        }
        return FALSE;
    }

    /* 3. 常规空洞扫描路径：从 first_free 起交替查找 0 段起止点 */
    const uint64 *alloc_map = PCPU_ALLOC_MAP(dir);
    uint32 pos     = (uint32)dir->first_free;
    uint32 max_run = 0U; /* 记录本目录实测最大连续空闲段长度，用于失败时收紧 contig_hint */

    while (pos < PCPU_BMAP_BITS) {
        uint32 run_start = bitmap_find_next_zero(alloc_map, PCPU_BMAP_BITS, pos);
        if (run_start >= PCPU_BMAP_BITS) break;

        uint32 run_end = bitmap_find_next_one(alloc_map, PCPU_BMAP_BITS, run_start);
        uint32 run_len = run_end - run_start;
        if (run_len > max_run) max_run = run_len;

        /* 将空洞起点向上对齐至 align_bits 边界，检查剩余长度是否足以容纳 need_bits */
        uint32 aligned_start = (run_start + align_mask) & (~align_mask);
        if (aligned_start + need_bits <= run_end) {
            *out_pos = aligned_start;
            return TRUE;
        }
        pos = run_end;
    }

    /* 4. 扫描完整个目录仍装不下：用精确测得的 max_run 更新 contig_hint，避免后续同类请求重复扫表 */
    dir->contig_hint = (uint16)max_run;
    return FALSE;
}

/**
 * @brief 提交单次目录内分配：挂载物理页、全核清零、置位双位图并维护目录游标
 *
 * 提交顺序严格保证“先挂载后修改元数据”：
 *   若 pcpu_populate_range() 发生 OOM 失败，位图与游标均保持原状，无需额外回滚。
 *
 * @param dir_idx   目标目录号
 * @param alloc_pos 已选定的起始位下标
 * @param need_bits 分配占用的连续 8 B 槽位数
 * @return boolean  提交成功返回 TRUE，物理页挂载 OOM 返回 FALSE
 */
static boolean pcpu_commit_in_dir(uint32 dir_idx, uint32 alloc_pos, uint32 need_bits) {
    pcpu_dir_entry_t *dir       = &g_pcpu.dirs[dir_idx];
    uint64           *alloc_map = PCPU_ALLOC_MAP(dir);
    uint64           *bound_map = PCPU_BOUND_MAP(dir);

    /* 计算本次对象覆盖的闭区间末尾位，以及跨及的 4 KB 页号区间 [pg_start, pg_end] */
    uint32 end_bit_incl = alloc_pos + need_bits - 1U;
    uint32 pg_start     = alloc_pos >> PCPU_BITS_PER_PAGE_SHIFT;
    uint32 pg_end       = end_bit_incl >> PCPU_BITS_PER_PAGE_SHIFT;

    /* 第一步：确保跨及的 4 KB 页已全核挂载（命中滞回空页直接零开销复用） */
    if (!pcpu_populate_range(dir_idx, pg_start, pg_end)) {
        return FALSE;
    }

    /* 第二步：对所有逻辑 CPU 精确清零本次对象内存（防止复用旧页时残留脏数据） */
    uint64 obj_off   = (((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT) +
                       (((uint64)alloc_pos) << PCPU_MIN_ALLOC_SHIFT);
    uint64 obj_bytes = ((uint64)need_bits) << PCPU_MIN_ALLOC_SHIFT;
    for (uint32 cpu = 0U; cpu < cpu_topo.nr_possible_cpus; cpu++) {
        asm_mem_set((void *)pcpu_cpu_off_to_va(cpu, obj_off), 0, obj_bytes);
    }

    /* 第三步：提交双位图（alloc_map 标记整个对象占用，bound_map 仅在末位打结束标记） */
    bitmap_set_range(alloc_map, alloc_pos, need_bits);
    bitmap_set_bit(bound_map, end_bit_incl);

    /* 第四步：若本次分配落入滞回缓冲空页，将其从 empty_map 中摘除并扣减全局空页计数 */
    uint32 pg_cnt      = (pg_end - pg_start) + 1U;
    uint64 range_mask  = (pg_cnt >= 64U) ? (~0ULL) : (((1ULL << pg_cnt) - 1ULL) << pg_start);
    uint64 reused_mask = dir->empty_map & range_mask;
    if (reused_mask != 0ULL) {
        dir->empty_map        &= (~reused_mask);
        g_pcpu.empty_4k_pages -= asm_popcnt(reused_mask);
    }

    /* 第五步：维护目录摘要游标（free_bits / high_water / first_free / contig_hint） */
    dir->free_bits = (uint16)(dir->free_bits - (uint16)need_bits);
    if (alloc_pos + need_bits > (uint32)dir->high_water) {
        dir->high_water = (uint16)(alloc_pos + need_bits);
    }

    if (dir->free_bits == 0U) {
        /* 目录已完全占满：first_free 置哨兵值 32768，连续上界归 0 */
        dir->first_free  = (uint16)PCPU_BMAP_BITS;
        dir->contig_hint = 0U;
    } else {
        /* 若刚好从 first_free 起始分配，将其向右推进到下一个空闲位 */
        if (alloc_pos == (uint32)dir->first_free) {
            dir->first_free = (uint16)bitmap_find_next_zero(alloc_map,
                                                            PCPU_BMAP_BITS,
                                                            alloc_pos + need_bits);
        }
        /* 保持 contig_hint 永不低估且不超过剩余总空闲量 */
        if (dir->first_free == dir->high_water) {
            dir->contig_hint = (uint16)(PCPU_BMAP_BITS - dir->high_water);
        } else if (dir->contig_hint > dir->free_bits) {
            dir->contig_hint = dir->free_bits;
        }
    }

    return TRUE;
}

/**
 * @brief 两级优先目录分配引擎：优先复用已激活目录，全部不足时激活最低地址未激活目录
 *
 * 策略设计：
 *   - 第一阶段（已激活目录内低地址优先）：避免跳过有空间的已激活目录而白白激活新目录（省 8 KB 位图与全核物理页）；
 *   - 第二阶段（空洞/新目录低地址兜底）：利用第一阶段顺手记录的 first_uninit 或 max_active_dir，O(1) 定位最低未激活目录；
 *   - OOM 短路：第一阶段提交失败即直接返回 0，不再尝试激活新目录徒增开销。
 *
 * @param need_bits  所需连续 8 B 槽位数
 * @param align_bits 所需对齐粒度（按 8 B 槽位计）
 * @return uint64    成功返回 Per-CPU 窗口内字节偏移（必 > 0），失败返回 0ULL
 */
static uint64 pcpu_try_alloc_dir(uint32 need_bits, uint32 align_bits) {
    uint32 first_uninit = PCPU_DIR_COUNT;
    uint32 start_dir    = PCPU_FIRST_DYN_DIR;

    /* 第一阶段：低地址优先扫描 [start_dir, max_active_dir) 内所有已激活目录 */
    for (uint32 dir_idx = start_dir; dir_idx < g_pcpu.max_active_dir; dir_idx++) {
        pcpu_dir_entry_t *dir = &g_pcpu.dirs[dir_idx];

        /* 遇到已回收的空洞目录先不激活，仅记录最低地址空洞留作第二阶段兜底 */
        if (dir->bmap == NULL) {
            if (first_uninit == PCPU_DIR_COUNT) first_uninit = dir_idx;
            continue;
        }

        uint32 alloc_pos = 0U;
        if (pcpu_find_in_dir(dir, need_bits, align_bits, &alloc_pos)) {
            /* 提交失败说明物理内存耗尽（OOM），直接返回，不再尝试激活新目录 */
            if (!pcpu_commit_in_dir(dir_idx, alloc_pos, need_bits)) {
                return 0ULL;
            }
            return (((uint64)dir_idx) << PCPU_BMAP_SPAN_SHIFT) +
                   (((uint64)alloc_pos) << PCPU_MIN_ALLOC_SHIFT);
        }
    }

    /*
     * 第二阶段：所有已激活目录均无足够空间，确定最低地址未激活目录。
     * 若第一阶段未遇到空洞，直接取 max(max_active_dir, start_dir)：
     *   - 常规情况：max_active_dir 之后必然全是未激活目录，O(1) 命中，省去二次循环；
     *   - 边界情况：静态区恰好填满整数个 256 KB 目录时 max_active_dir == 0 < start_dir，
     *     取 start_dir 防止误把静态满目录当成未激活目录。
     */
    if (first_uninit == PCPU_DIR_COUNT) {
        first_uninit = (g_pcpu.max_active_dir > start_dir)
                       ? g_pcpu.max_active_dir
                       : start_dir;
    }
    if (first_uninit >= PCPU_DIR_COUNT) return 0ULL;

    /* 激活新目录（目录首地址按 256 KB 对齐，天然满足 <= 32 KB 的任意对齐要求，直接从位 0 分配） */
    if (!pcpu_activate_dir(first_uninit)) return 0ULL;

    if (!pcpu_commit_in_dir(first_uninit, 0U, need_bits)) {
        /* 首笔分配挂载物理页失败：立即卸载刚激活的空目录，避免泄漏 8 KB 位图 */
        pcpu_deactivate_dir(first_uninit);
        return 0ULL;
    }
    return ((uint64)first_uninit) << PCPU_BMAP_SPAN_SHIFT;
}

/* =========================================================================
 * 5. 对外动态分配、释放与主动收缩接口
 * ========================================================================= */

/**
 * @brief 按指定字节大小与对齐要求动态分配 Per-CPU 对象
 *
 * @param size  请求字节数（向上对齐至 8 B 粒度，最大 32 KB，不可为 0）
 * @param align 对齐字节数（须为 2 的幂且 <= 32 KB；小于 8 B 自动提升为 8 B）
 * @return void* 成功返回 Per-CPU 窗口内偏移量（强转为指针，配合 %gs 或 pcpu_cpu_off_to_va 使用）；
 *               参数非法、虚拟窗口耗尽或物理内存 OOM 返回 NULL
 */
void *alloc_percpu_align(uint64 size, uint64 align) {
    /* 1. 对齐下限收敛与尺寸向上取整至最小 8 B 粒度 */
    if (align < PCPU_MIN_ALLOC_SIZE) align = PCPU_MIN_ALLOC_SIZE;
    uint64 size_aligned = align_up(size, PCPU_MIN_ALLOC_SIZE);

    /* 2. 合法性校验：尺寸非 0 且 <= 32 KB；对齐必须为 2 的幂且 <= 32 KB */
    if (size_aligned == 0ULL || size_aligned > PCPU_MAX_ALLOC_SIZE ||
        (align & (align - 1ULL)) != 0ULL || align > PCPU_MAX_ALLOC_ALIGN) {
        return NULL;
    }

    /* 3. 将字节参数换算为 8 B 槽位（bit）单位 */
    uint32 need_bits  = (uint32)(size_aligned >> PCPU_MIN_ALLOC_SHIFT);
    uint32 align_bits = (uint32)(align >> PCPU_MIN_ALLOC_SHIFT);
    uint64 result_off = 0ULL;

    /* 4. 加锁执行目录分配 */
    spin_lock(&g_pcpu.lock);
    result_off = pcpu_try_alloc_dir(need_bits, align_bits);
    spin_unlock(&g_pcpu.lock);

    return (void *)result_off;
}

/**
 * @brief 释放动态分配的 Per-CPU 对象
 *
 * 安全防护与内存回收流程：
 *   1. 指针合法性检查：拦截 NULL、越界、非 8 B 对齐、试图释放静态 Per-CPU 变量；
 *   2. 双位图安全校验：拦截未激活目录、重复释放（Double-Free）及指向对象内部的野指针；
 *   3. O(1) 边界还原：查 bound_map 得到对象精确长度，清理双位图并精确维护四个摘要游标；
 *   4. 滞回缓冲管理：单缓存行检测新变空的 4 KB 页并登记入 empty_map，超 HIGH 水位时批量回收至 LOW；
 *   5. 懒卸载目录：若本目录已全空且不再持有任何滞回页，释放其 8 KB 双位图页。
 *
 * @param ptr 由 alloc_percpu / alloc_percpu_align 返回的 Per-CPU 偏移指针（允许传入 NULL）
 */
void free_percpu(void *ptr) {
    if (ptr == NULL) return;

    /* 1. 偏移范围与 8 B 最小粒度对齐校验 */
    uint64 off = (uint64)ptr;
    if (off >= PERCPU_WINDOW_SIZE || (off & ((uint64)PCPU_MIN_ALLOC_SIZE - 1ULL)) != 0ULL) {
        PR_ERROR("percpu: free invalid or unaligned ptr %#lx\n", off);
        return;
    }

    /* 2. 禁止释放编译期静态 Per-CPU 变量（位于 [0, PCPU_STATIC_END_OFF)） */
    if (off < PCPU_STATIC_END_OFF) {
        PR_ERROR("percpu: attempt to free static percpu var off:%#lx end_off:%#lx\n",
                 off, PCPU_STATIC_END_OFF);
        return;
    }

    /* 3. 拆分目录下标与目录内起始位下标 */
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

    /* 4. 拦截重复释放（Double-Free）：对象起始位在 alloc_map 中必为 1 */
    if (!bitmap_test_bit(alloc_map, bit_start)) {
        PR_ERROR("percpu: double free detected off:%#lx bit_start:%u\n", off, bit_start);
        spin_unlock(&g_pcpu.lock);
        return;
    }

    /*
     * 5. 拦截指向对象内部的野指针：
     *    若前一位（bit_start - 1）已占用且不是上一个对象的结束边界（bound_map == 0），
     *    说明 bit_start 位于某个活跃对象的中间位置而非合法起始地址。
     */
    if (bit_start > 0U &&
        bitmap_test_bit(alloc_map, bit_start - 1U) &&
        !bitmap_test_bit(bound_map, bit_start - 1U)) {
        PR_ERROR("percpu: interior wild pointer free detected off:%#lx bit_start:%u\n",
                 off, bit_start);
        spin_unlock(&g_pcpu.lock);
        return;
    }

    /* 6. O(1) 查 bound_map 还原对象结束位与精确长度 */
    uint32 bit_end_incl = bitmap_find_next_one(bound_map, PCPU_BMAP_BITS, bit_start);
    if (bit_end_incl >= PCPU_BMAP_BITS) {
        PR_ERROR("percpu: bound_map corrupted off:%#lx bit_start:%u\n", off, bit_start);
        spin_unlock(&g_pcpu.lock);
        return;
    }

    uint32 bit_count = (bit_end_incl - bit_start) + 1U;

    /* 7. 清除双位图中的占用记录与结束边界标记 */
    bitmap_clear_range(alloc_map, bit_start, bit_count);
    bitmap_clear_bit(bound_map, bit_end_incl);

    /* 8. 维护目录摘要游标 */
    dir->free_bits = (uint16)(dir->free_bits + (uint16)bit_count);
    if (bit_start < (uint32)dir->first_free) {
        dir->first_free = (uint16)bit_start;
    }
    /* 若本次释放恰好紧贴 high_water 顶部，逆向扫描精确收缩高水位 */
    if ((bit_end_incl + 1U) == (uint32)dir->high_water) {
        uint32 prev_one = bitmap_find_prev_one(alloc_map, bit_start);
        dir->high_water = (prev_one < bit_start) ? (uint16)(prev_one + 1U) : 0U;
    }
    /* 释放可能将相邻空洞合并成更大连续段：无空洞时取精确尾部，有空洞时保守放宽至 free_bits */
    dir->contig_hint = (dir->first_free == dir->high_water)
                           ? (uint16)(PCPU_BMAP_BITS - dir->high_water)
                           : dir->free_bits;

    /* 9. 单缓存行空页检测：将本次释放导致全空的 4 KB 页登记入本目录滞回缓冲 */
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
        dir->empty_map        |= newly_empty_mask;
        g_pcpu.empty_4k_pages += asm_popcnt(newly_empty_mask);
    }

    /* 10. 滞回高水位触发：缓冲空页超过 HIGH (16) 时，按高地址优先批量回收至 LOW (4) */
    if (g_pcpu.empty_4k_pages > PCPU_EMPTY_PAGES_HIGH) {
        pcpu_reclaim_empty_pages_locked(PCPU_EMPTY_PAGES_LOW, PCPU_DIR_COUNT, 0ULL);
    }

    /* 11. 懒卸载检查：若本目录全空且不再持有任何滞回缓冲页，释放 8 KB 双位图页 */
    if ((uint32)dir->free_bits == PCPU_BMAP_BITS && dir->populated_map == 0ULL) {
        pcpu_deactivate_dir(dir_idx);
    }

    spin_unlock(&g_pcpu.lock);
}

/**
 * @brief 对外主动内存收缩接口（供内核内存紧缺或 shrinker 机制调用）
 *
 * 将全系统滞回缓冲中的 4 KB 空页按高地址优先回收，直至剩余不超过 target_empty_pages。
 * 传入 0 可强制清空全部滞回缓冲页。
 *
 * @param target_empty_pages 目标保留空页数（单核口径）
 * @return uint32            本次实际回收的单核口径 4 KB 页数
 */
uint32 alloc_percpu_reclaim(uint32 target_empty_pages) {
    spin_lock(&g_pcpu.lock);
    uint32 reclaimed = pcpu_reclaim_empty_pages_locked(target_empty_pages, PCPU_DIR_COUNT, 0ULL);
    spin_unlock(&g_pcpu.lock);
    return reclaimed;
}