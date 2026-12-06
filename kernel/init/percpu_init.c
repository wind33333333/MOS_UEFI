#include "../mm/percpu.h"
#include "printk.h"

/*
 * 阶段一初始化（依托 PMM 统一静态分支，直接复用 pcpu_populate_range 与 pcpu_activate_dir）：
 *   1. 全程不直接接触 memblock，页表映射与 NUMA 分配完全复用运行期引擎；
 *   2. 绕开 alloc_percpu_align 的 32 KB 上限与偏移 0 冲突，直接从偏移 0 挂载静态区；
 *   3. 静态尾目录激活后永久锁定前置静态位，随后与纯动态目录完全统一管理。
 */
boolean percpu_static_init() {
    uint64 vaddr_base =  vm_layout.percpu_vaddr_start;
    void *template_vaddr = (void*)_init_percpu_static_va;
    uint64 static_size = _end_percpu_static - _start_percpu_static;
    uint32 nr_cpus = cpu_topo.nr_possible_cpus;
    uint32 d;

    /* 1. 入参校验 */
    if (vaddr_base == 0ULL || (vaddr_base & (PCPU_PAGE_SIZE - 1ULL)) != 0ULL) {
        return FALSE;
    }
    if (nr_cpus == 0U || static_size >= (PERCPU_WINDOW_SIZE >> 1)) {
        return FALSE;
    }

    /* 2. 清零统一控制块并写入拓扑参数 */
    asm_mem_set(&g_pcpu, 0, (uint64)sizeof(g_pcpu));
    g_pcpu.vaddr_base    = vaddr_base;
    g_pcpu.stats.nr_cpus = nr_cpus;

    /* 3. 计算静态区结束偏移与所需 4 KB 页数（static_size == 0 时保留偏移 0 的 8 B 防护位） */
    uint64 static_end_off    = (static_size == 0ULL)
                                   ? (uint64)PCPU_MIN_ALLOC_SIZE
                                   : align_up(static_size, (uint64)PCPU_MIN_ALLOC_SIZE);
    uint64 static_aligned_4k = align_up(static_end_off, PCPU_PAGE_SIZE);
    uint32 static_pages      = (uint32)(static_aligned_4k >> PCPU_PAGE_SHIFT);

    g_pcpu.stats.static_end_off  = static_end_off;
    g_pcpu.stats.static_4k_pages = static_pages;

    uint32 tail_dir  = (uint32)(static_end_off >> PCPU_BMAP_SPAN_SHIFT);
    uint32 tail_bits = (uint32)((static_end_off & (uint64)PCPU_BMAP_SPAN_MASK)
                                >> PCPU_MIN_ALLOC_SHIFT);

    /* 4. 按 256 KB 目录批量挂载被静态区 100% 占满的前置目录 [0, tail_dir)（无需挂载位图） */
    for (d = 0U; d < tail_dir; d++) {
        if (!pcpu_populate_range(d, 0U, PCPU_PAGES_PER_DIR - 1U, TRUE)) {
            PR_ERROR("percpu: failed to populate full static dir %u\n", d);
            return FALSE;
        }
    }

    /* 5. 若存在静态尾部零头，直接复用 pcpu_activate_dir + pcpu_populate_range 统一建表并锁定静态位 */
    uint32 first_uninit_dir = tail_dir;
    if (tail_bits > 0U) {
        uint32 tail_static_pages = static_pages - (tail_dir * PCPU_PAGES_PER_DIR);

        if (!pcpu_activate_dir(tail_dir)) {
            PR_ERROR("percpu: failed to activate static tail dir %u\n", tail_dir);
            return FALSE;
        }
        if (!pcpu_populate_range(tail_dir, 0U, tail_static_pages - 1U, TRUE)) {
            PR_ERROR("percpu: failed to populate static tail dir %u\n", tail_dir);
            return FALSE;
        }

        /* 永久锁定前置静态位：防止动态分配覆盖、防止静态页判空或卸载位图 */
        pcpu_dir_entry_t *dir = &g_pcpu.dirs[tail_dir];
        bitmap_set_range(dir->alloc_map, 0U, tail_bits);
        bitmap_set_bit(dir->bound_map, tail_bits - 1U);

        dir->free_bits   = (uint16)(PCPU_BMAP_BITS - tail_bits);
        dir->first_free  = (uint16)tail_bits;
        dir->high_water  = (uint16)tail_bits;
        dir->contig_hint = dir->free_bits;

        first_uninit_dir = tail_dir + 1U;
    }

    /* 6. 拷贝静态模板段初值到各核窗口头部 */
    if (static_size > 0ULL && template_vaddr != NULL) {
        for (uint32 cpu = 0U; cpu < nr_cpus; cpu++) {
            asm_mem_cpy((void *)pcpu_cpu_off_to_va(cpu, 0ULL), template_vaddr, static_size);
        }
    }

    /* 7. 将剩余纯动态目录标记为待懒激活 */
    for (d = first_uninit_dir; d < PCPU_DIR_COUNT; d++) {
        pcpu_mask_set(g_pcpu.uninit_mask, d);
    }

    /* 8. 配置 BSP（CPU 0）的 %gs 基址与偏移 0 自引用指针 */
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