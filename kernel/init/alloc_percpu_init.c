#include "../mm/alloc_percpu_internal.h"
#include "memblock_init.h"

/* =========================================================================
 * 早期 memblock 按 NUMA 节点分配钩子（仅启动期使用，随 .init_text 一并回收）
 * ========================================================================= */
uint64 pcpu_arch_memblock_alloc_node(uint64 size, uint64 align, uint32 node_id) {
     return memblock_alloc_node(size, align, (uint8)node_id);
}

/* =========================================================================
 * 纯 4 KB 页静态区初始化：为所有可能核心按本地 NUMA 挂载静态页并拷贝模板
 * ========================================================================= */
static boolean pcpu_init_static_4k(const void *template_vaddr,
                                   uint64 static_size,
                                   uint32 static_pages) {
    uint32 cpu;
    uint32 pg;

    for (cpu = 0U; cpu < g_pcpu_nr_cpus; cpu++) {
        uint32 node = pcpu_arch_cpu_to_node(cpu);
        uint64 cpu_va_base = pcpu_cpu_off_to_va(cpu, 0ULL);

        /* 逐页向该核本地 NUMA 的 memblock 申请 4 KB 物理页并清零映射 */
        for (pg = 0U; pg < static_pages; pg++) {
            uint64 phys = pcpu_arch_memblock_alloc_node(PCPU_PAGE_SIZE,
                                                        PCPU_PAGE_SIZE,
                                                        node);
            if (phys == 0ULL) {
                pcpu_arch_log_warn("percpu: 4KB static memblock OOM",
                                   (uint64)cpu, (uint64)pg);
                return FALSE;
            }

            pcpu_memzero(pcpu_arch_phys_to_virt(phys), PCPU_PAGE_SIZE);

            uint64 vaddr = cpu_va_base + (((uint64)pg) << PCPU_PAGE_SHIFT);
            if (!pcpu_arch_vmm_map_4k(vaddr, phys)) {
                pcpu_arch_log_warn("percpu: 4KB static vmm map failed", vaddr, phys);
                return FALSE;
            }
        }

        /* 若提供了 .data..percpu 初始模板，则将非零初值复制到本核起始地址 */
        if (static_size > 0ULL && template_vaddr != NULL) {
            pcpu_memcpy((void *)cpu_va_base, template_vaddr, static_size);
        }
    }

    return TRUE;
}

/* =========================================================================
 * 对外初始化接口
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

    g_pcpu_vaddr_base = vaddr_base;
    g_pcpu_nr_cpus    = nr_cpus;

    /*
     * 2. 计算静态区实际所需 4 KB 页数与动态区精确起点：
     *    - 若 static_size == 0：仍保留偏移 0 的 8 字节作为 NULL 防护位，避免动态分配返回 0；
     *    - 若 static_size > 0 ：向上按 8 字节对齐，紧随静态区最后一个变量之后立即纳入动态区。
     */
    uint64 static_aligned_4k = pcpu_align_up_u64(static_size, PCPU_PAGE_SIZE);
    uint32 static_pages      = (uint32)(static_aligned_4k >> PCPU_PAGE_SHIFT);
    uint64 static_end_off    = (static_size == 0ULL)
                                   ? (uint64)PCPU_MIN_ALLOC_SIZE
                                   : pcpu_align_up_u64(static_size, (uint64)PCPU_MIN_ALLOC_SIZE);

    /* 3. 纯 4 KB 页映射所有核心的静态区 */
    if (!pcpu_init_static_4k(template_vaddr, static_size, static_pages)) {
        return FALSE;
    }

    /*
     * 4. 划分目录状态，将静态末页余量及所在 256 KB 目录剩余空间纳入动态管理：
     *    - [0, tail_dir)      : 100% 被静态区填满的完整目录，不加入动态掩码
     *    - tail_dir           : 静态尾混合目录（若 tail_static_bits > 0），记录已预映射的静态页掩码，
     *                           加入 uninit_mask 待首次动态分配时懒激活并复用剩余空间
     *    - (tail_dir, 512)    : 纯动态未激活目录，populated_map = 0，加入 uninit_mask
     */
    uint32 tail_dir         = (uint32)(static_end_off >> PCPU_BMAP_SPAN_SHIFT);
    uint32 tail_static_bits = (uint32)((static_end_off & (uint64)PCPU_BMAP_SPAN_MASK)
                                       >> PCPU_MIN_ALLOC_SHIFT);

    g_pcpu_static_end_off       = static_end_off;
    g_pcpu_tail_dir             = tail_dir;
    g_pcpu_tail_static_bits     = tail_static_bits;
    g_pcpu_first_dyn_dir        = tail_dir;
    g_pcpu_stat_static_4k_pages = static_pages;

    /* 清空全局目录表与掩码 */
    pcpu_memzero(g_pcpu_dir, (uint64)sizeof(g_pcpu_dir));
    pcpu_memzero(g_pcpu_avail_mask, (uint64)sizeof(g_pcpu_avail_mask));
    pcpu_memzero(g_pcpu_uninit_mask, (uint64)sizeof(g_pcpu_uninit_mask));

    /* 标记被静态区完全占满的前置目录 */
    for (d = 0U; d < tail_dir; d++) {
        g_pcpu_dir[d].populated_map = ~0ULL;
    }

    /* 配置静态尾混合目录中已被 memblock 映射好的 4 KB 页位图 */
    uint32 tail_static_pages = static_pages - (tail_dir * PCPU_PAGES_PER_DIR);
    if (tail_static_pages > 0U) {
        g_pcpu_dir[tail_dir].populated_map = (tail_static_pages >= 64U)
                                                 ? (~0ULL)
                                                 : ((1ULL << tail_static_pages) - 1ULL);
    }

    /* 从 tail_dir 到 511 全部注册为未激活的动态候选目录 */
    for (d = tail_dir; d < PCPU_DIR_COUNT; d++) {
        pcpu_mask_set(g_pcpu_uninit_mask, d);
    }

    asm_wrmsr(GS_BASE_MSR,vaddr_base);
    THIS_CCB->self = (void*)vaddr_base;

    g_pcpu_early_ready = TRUE;
    return TRUE;
}

void alloc_percpu_dynamic_enable(void) {
    if (g_pcpu_early_ready) {
        g_pcpu_dyn_ready = TRUE;
    }
}