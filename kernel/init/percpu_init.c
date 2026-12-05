#include "../mm/percpu.h"
#include "memblock_init.h"
#include "printk.h"

/* =========================================================================
 * 1. 纯 4 KB 页静态区初始化：为所有核心按本地 NUMA 挂载静态页并拷贝模板
 * ========================================================================= */
static boolean pcpu_init_static_4k(const void *template_vaddr,
                                   uint64 static_size,
                                   uint32 static_pages) {
    for (uint32 cpu = 0U; cpu < g_pcpu.stats.nr_cpus; cpu++) {
        uint64 cpu_va_base = pcpu_cpu_off_to_va(cpu, 0ULL);

        for (uint32 pg = 0U; pg < static_pages; pg++) {
            uint64 phys = memblock_alloc_node(PCPU_PAGE_SIZE, PCPU_PAGE_SIZE,
                                              cpu_lid_to_numa_lid(cpu));
            if (phys == 0ULL) {
                PR_ERROR("percpu: 4KB static memblock OOM cpu:%u pg:%u\n", cpu, pg);
                return FALSE;
            }

            /* 静态页仅在启动期挂载一次，清零确保未初始化静态变量与末页缝隙为 0 */
            asm_mem_set(pa_to_va(phys), 0, PCPU_PAGE_SIZE);

            uint64 vaddr = cpu_va_base + (((uint64)pg) << PCPU_PAGE_SHIFT);
            if (vm_map_range(&kernel_space, vaddr, phys, PAGE_4K_SIZE,
                             PAGE_KERNEL_DATA_RW | SW_FLAG_MAX_4K) != VM_SUCCESS) {
                PR_ERROR("percpu: 4KB static vmm map failed vaddr:%#lx paddr:%#lx\n",
                         vaddr, phys);
                return FALSE;
            }
        }

        /* 将静态模板段中的非零初值复制到当前核心窗口头部 */
        if (static_size > 0ULL && template_vaddr != NULL) {
            asm_mem_cpy((void *)cpu_va_base, template_vaddr, static_size);
        }
    }

    return TRUE;
}

/* =========================================================================
 * 2. 为静态尾混合目录前置挂载双位图并标记静态占用（彻底统一运行期逻辑）
 * ========================================================================= */
static boolean pcpu_init_static_tail_dir(uint32 tail_dir,
                                         uint32 tail_static_bits,
                                         uint32 tail_static_pages) {
    uint64 alloc_phys = memblock_alloc(PCPU_PAGE_SIZE, PCPU_PAGE_SIZE);
    if (alloc_phys == 0ULL) {
        PR_ERROR("percpu: static tail alloc_map memblock OOM\n");
        return FALSE;
    }

    uint64 bound_phys = memblock_alloc(PCPU_PAGE_SIZE, PCPU_PAGE_SIZE);
    if (bound_phys == 0ULL) {
        PR_ERROR("percpu: static tail bound_map memblock OOM\n");
        return FALSE;
    }

    uint64 *alloc_map = pa_to_va(alloc_phys);
    uint64 *bound_map = pa_to_va(bound_phys);
    asm_mem_set(alloc_map, 0, PCPU_PAGE_SIZE);
    asm_mem_set(bound_map, 0, PCPU_PAGE_SIZE);

    /*
     * 永久锁定静态前置区域：
     * 1. alloc_map[0 .. tail_static_bits - 1] 恒为 1，确保动态分配永不覆盖静态变量，
     *    同时使静态页永不判空（绝不进入滞回缓冲或误归还 Buddy），且 free_bits 恒 < 32768
     *    （绝不误卸载 memblock 分配的双位图页）；
     * 2. bound_map[tail_static_bits - 1] 置 1，使紧贴静态区末尾的首个动态对象在释放时
     *    能够合法通过“非对象内部野指针”边界校验。
     */
    bitmap_set_range(alloc_map, 0U, tail_static_bits);
    bitmap_set_bit(bound_map, tail_static_bits - 1U);

    pcpu_dir_entry_t *dir = &g_pcpu.dirs[tail_dir];
    dir->alloc_map        = alloc_map;
    dir->bound_map        = bound_map;
    dir->populated_map    = (tail_static_pages >= 64U)
                                ? (~0ULL)
                                : ((1ULL << tail_static_pages) - 1ULL);

    dir->free_bits   = (uint16)(PCPU_BMAP_BITS - tail_static_bits);
    dir->first_free  = (uint16)tail_static_bits;
    dir->high_water  = (uint16)tail_static_bits;
    dir->contig_hint = dir->free_bits;

    /* 直接并入常规 avail_mask，运行期分配/释放/滞回完全统一，不再特判静态尾目录 */
    pcpu_mask_set(g_pcpu.avail_mask, tail_dir);
    g_pcpu.stats.active_dirs++;
    return TRUE;
}

/* =========================================================================
 * 3. 对外初始化接口
 * ========================================================================= */

boolean alloc_percpu_early_init(uint64 vaddr_base,
                                const void *template_vaddr,
                                uint64 static_size,
                                uint32 nr_cpus) {
    uint32 d;

    /* 1. 入参校验：基址必须 4 KB 对齐，核数非 0，静态段不超过单核窗口一半 */
    if (vaddr_base == 0ULL || (vaddr_base & (PCPU_PAGE_SIZE - 1ULL)) != 0ULL) {
        return FALSE;
    }
    if (nr_cpus == 0U || static_size >= (PERCPU_WINDOW_SIZE >> 1)) {
        return FALSE;
    }

    /* 2. 清零统一控制块（同时将 empty_dir_mask / empty_maps / empty_4k_pages 归零） */
    asm_mem_set(&g_pcpu, 0, (uint64)sizeof(g_pcpu));
    g_pcpu.vaddr_base    = vaddr_base;
    g_pcpu.stats.nr_cpus = nr_cpus;

    /*
     * 3. 计算静态区结束偏移与所需 4 KB 页数：
     *    即使 static_size == 0，也保留偏移 0 的 8 B 防护位并预映射首张 4 KB 页，
     *    严格保持不变量：“alloc_map 中任何置 1 位对应的 4 KB 页在 populated_map 中恒为 1”。
     */
    uint64 static_end_off    = (static_size == 0ULL)
                                   ? (uint64)PCPU_MIN_ALLOC_SIZE
                                   : align_up(static_size, (uint64)PCPU_MIN_ALLOC_SIZE);
    uint64 static_aligned_4k = align_up(static_end_off, PCPU_PAGE_SIZE);
    uint32 static_pages      = (uint32)(static_aligned_4k >> PCPU_PAGE_SHIFT);

    g_pcpu.stats.static_end_off  = static_end_off;
    g_pcpu.stats.static_4k_pages = static_pages;

    /* 4. 为所有逻辑核按本地 NUMA 挂载静态区 4 KB 页并拷贝模板 */
    if (!pcpu_init_static_4k(template_vaddr, static_size, static_pages)) {
        return FALSE;
    }

    /*
     * 5. 划分目录状态：
     *    - [0, tail_dir) : 被静态区 100% 占满的前置目录，不挂位图、不入掩码，动态路径自动跳过；
     *    - tail_dir      : 若存在静态尾部零头（tail_bits > 0），立即挂载双位图并置入 avail_mask；
     *    - 其余后续目录   : 全部置入 uninit_mask，待运行期按需由 Buddy 懒激活。
     */
    uint32 tail_dir  = (uint32)(static_end_off >> PCPU_BMAP_SPAN_SHIFT);
    uint32 tail_bits = (uint32)((static_end_off & (uint64)PCPU_BMAP_SPAN_MASK)
                                >> PCPU_MIN_ALLOC_SHIFT);

    for (d = 0U; d < tail_dir; d++) {
        g_pcpu.dirs[d].populated_map = ~0ULL;
    }

    uint32 first_uninit_dir = tail_dir;
    if (tail_bits > 0U) {
        uint32 tail_static_pages = static_pages - (tail_dir * PCPU_PAGES_PER_DIR);
        if (!pcpu_init_static_tail_dir(tail_dir, tail_bits, tail_static_pages)) {
            return FALSE;
        }
        first_uninit_dir = tail_dir + 1U;
    }

    for (d = first_uninit_dir; d < PCPU_DIR_COUNT; d++) {
        pcpu_mask_set(g_pcpu.uninit_mask, d);
    }

    /* 6. 配置 BSP（CPU 0）的 %gs 基址与偏移 0 自引用指针 */
    asm_wrmsr(GS_BASE_MSR, vaddr_base);
    THIS_CCB->self = (void *)vaddr_base;

    g_pcpu.state = PCPU_STATE_EARLY;
    return TRUE;
}

void alloc_percpu_dynamic_enable(void) {
    if (g_pcpu.state == PCPU_STATE_EARLY) {
        g_pcpu.state = PCPU_STATE_READY;
    }
}