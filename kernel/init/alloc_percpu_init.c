#include "../mm/alloc_percpu_internal.h"
#include "memblock_init.h"

/* =========================================================================
 * 1. 早期 memblock 按 NUMA 节点分配钩子（仅启动期使用，随 .init_text 回收）
 * ========================================================================= */
uint64 pcpu_arch_memblock_alloc_node(uint64 size, uint64 align, uint32 node_id) {
    return memblock_alloc_node(size, align, (uint8)node_id);
}

/* =========================================================================
 * 2. 纯 4 KB 页静态区初始化：为所有核心按本地 NUMA 挂载静态页并拷贝模板
 * ========================================================================= */
static boolean pcpu_init_static_4k(const void *template_vaddr,
                                   uint64 static_size,
                                   uint32 static_pages) {

    for (uint32 cpu = 0U; cpu < g_pcpu.stats.nr_cpus; cpu++) {
        uint32 node        = pcpu_arch_cpu_to_node(cpu);
        uint64 cpu_va_base = pcpu_cpu_off_to_va(cpu, 0ULL);

        for (uint32 pg = 0U; pg < static_pages; pg++) {
            uint64 phys = pcpu_arch_memblock_alloc_node(PCPU_PAGE_SIZE,
                                                        PCPU_PAGE_SIZE,
                                                        node);
            if (phys == 0ULL) {
                pcpu_arch_log_warn("percpu: 4KB static memblock OOM",
                                   (uint64)cpu, (uint64)pg);
                return FALSE;
            }

            /* 静态页仅在启动期挂载一次，清零确保未初始化静态变量与末页缝隙为 0 */
            pcpu_memzero(pcpu_arch_phys_to_virt(phys), PCPU_PAGE_SIZE);

            uint64 vaddr = cpu_va_base + (((uint64)pg) << PCPU_PAGE_SHIFT);
            if (!pcpu_arch_vmm_map_4k(vaddr, phys)) {
                pcpu_arch_log_warn("percpu: 4KB static vmm map failed", vaddr, phys);
                return FALSE;
            }
        }

        /* 将静态模板段中的非零初值复制到当前核心窗口头部 */
        if (static_size > 0ULL && template_vaddr != NULL) {
            pcpu_memcpy((void *)cpu_va_base, template_vaddr, static_size);
        }
    }

    return TRUE;
}

/* =========================================================================
 * 3. 为静态尾混合目录前置挂载双位图并标记静态占用（彻底统一运行期逻辑）
 * ========================================================================= */
static boolean pcpu_init_static_tail_dir(uint32 tail_dir,
                                         uint32 tail_static_bits,
                                         uint32 tail_static_pages) {
    /* 此时 BSP 尚未写入 %gs，直接取逻辑核 0 所属 NUMA 节点 */
    uint32 bsp_node   = pcpu_arch_cpu_to_node(0U);
    uint64 alloc_phys = pcpu_arch_memblock_alloc_node(PCPU_PAGE_SIZE, PCPU_PAGE_SIZE, bsp_node);
    if (alloc_phys == 0ULL) {
        pcpu_arch_log_warn("percpu: static tail alloc_map memblock OOM", (uint64)tail_dir, 0ULL);
        return FALSE;
    }

    uint64 bound_phys = pcpu_arch_memblock_alloc_node(PCPU_PAGE_SIZE, PCPU_PAGE_SIZE, bsp_node);
    if (bound_phys == 0ULL) {
        pcpu_arch_log_warn("percpu: static tail bound_map memblock OOM", (uint64)tail_dir, 0ULL);
        return FALSE;
    }

    uint64 *alloc_map = (uint64 *)pcpu_arch_phys_to_virt(alloc_phys);
    uint64 *bound_map = (uint64 *)pcpu_arch_phys_to_virt(bound_phys);
    pcpu_memzero(alloc_map, PCPU_PAGE_SIZE);
    pcpu_memzero(bound_map, PCPU_PAGE_SIZE);

    /*
     * 永久锁定静态前置区域：
     * 1. alloc_map[0 .. tail_static_bits - 1] 恒为 1，确保动态分配永不覆盖静态变量，
     *    同时使静态页永不判空（绝不误归还 Buddy）且目录 free_bits 恒 < 32768（绝不误卸载 memblock 位图页）；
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

    /* 直接并入常规 avail_mask，运行期分配/释放完全统一，不再区分静态尾目录 */
    pcpu_mask_set(g_pcpu.avail_mask, tail_dir);
    g_pcpu.stats.active_dirs++;
    return TRUE;
}

/* =========================================================================
 * 4. 对外初始化接口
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

    /* 2. 清零统一控制块并写入拓扑参数 */
    pcpu_memzero(&g_pcpu, (uint64)sizeof(g_pcpu));
    g_pcpu.vaddr_base = vaddr_base;
    g_pcpu.stats.nr_cpus    = nr_cpus;

    /*
     * 3. 计算静态区结束偏移与所需 4 KB 页数：
     *    即使 static_size == 0，也保留偏移 0 的 8 B 防护位并预映射首张 4 KB 页，
     *    严格保持不变量：“alloc_map 中任何置 1 位对应的 4 KB 页在 populated_map 中恒为 1”。
     */
    uint64 static_end_off    = (static_size == 0ULL)
                                   ? (uint64)PCPU_MIN_ALLOC_SIZE
                                   : pcpu_align_up_u64(static_size, (uint64)PCPU_MIN_ALLOC_SIZE);
    uint64 static_aligned_4k = pcpu_align_up_u64(static_end_off, PCPU_PAGE_SIZE);
    uint32 static_pages      = (uint32)(static_aligned_4k >> PCPU_PAGE_SHIFT);

    g_pcpu.stats.static_end_off       = static_end_off;
    g_pcpu.stats.static_4k_pages      = static_pages;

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

    g_pcpu.state = (uint8)PCPU_STATE_EARLY;
    return TRUE;
}

void alloc_percpu_dynamic_enable(void) {
    if (g_pcpu.state == (uint8)PCPU_STATE_EARLY) {
        g_pcpu.state = (uint8)PCPU_STATE_READY;
    }
}