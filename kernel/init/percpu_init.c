#include "../mm/percpu.h"
#include "printk.h"

/* 计算静态区页数与尾目录几何参数 */
#define STATIC_ALIGNED_4K   ((PCPU_STATIC_END_OFF + PCPU_PAGE_SIZE - 1ULL) & ~(PCPU_PAGE_SIZE - 1ULL))
#define STATIC_PAGES        ((uint32)(STATIC_ALIGNED_4K >> PCPU_PAGE_SHIFT))
#define STATIC_TAIL_DIR     ((uint32)(PCPU_STATIC_END_OFF >> PCPU_BMAP_SPAN_SHIFT))
#define STATIC_TAIL_BITS    ((uint32)((PCPU_STATIC_END_OFF & (uint64)PCPU_BMAP_SPAN_MASK) >> PCPU_MIN_ALLOC_SHIFT))
#define STATIC_TAIL_LAST_PG ((STATIC_PAGES - (STATIC_TAIL_DIR * PCPU_PAGES_PER_DIR)) - 1U)

/*
 * 静态区初始化（依托 PMM 统一静态分支门面，直接复用 pcpu_populate_range 与 pcpu_activate_dir）：
 *   1. 绕开 alloc_percpu_align 的 32 KB 上限与偏移 0 冲突，直接从偏移 0 挂载静态区；
 *   2. 静态尾目录激活后永久锁定前置静态位，随后与纯动态目录完全统一管理。
 */
boolean percpu_static_init(void) {
    uint64 percpu_vbase = vm_layout.percpu_vaddr_start;
    uint32 nr_cpus = cpu_topo.nr_possible_cpus;
    uint32 d;

    if (nr_cpus == 0U || PCPU_STATIC_SIZE >= (PERCPU_WINDOW_SIZE >> 1)) {
        return FALSE;
    }

    /* 1. 挂载被静态区 100% 占满的前置目录 [0, STATIC_TAIL_DIR)（无需挂载位图页） */
    for (d = 0U; d < STATIC_TAIL_DIR; d++) {
        if (!pcpu_populate_range(d, 0U, PCPU_PAGES_PER_DIR - 1U, TRUE)) {
            PR_ERROR("percpu: failed to populate full static dir %u\n", d);
            return FALSE;
        }
    }

    /* 2. 若存在静态尾部零头，复用 pcpu_activate_dir + pcpu_populate_range 并永久锁定静态位 */
    if (STATIC_TAIL_BITS > 0U) {
        if (!pcpu_activate_dir(STATIC_TAIL_DIR)) {
            PR_ERROR("percpu: failed to activate static tail dir %u\n", STATIC_TAIL_DIR);
            return FALSE;
        }
        if (!pcpu_populate_range(STATIC_TAIL_DIR, 0U, STATIC_TAIL_LAST_PG, TRUE)) {
            PR_ERROR("percpu: failed to populate static tail dir %u\n", STATIC_TAIL_DIR);
            return FALSE;
        }

        /* 永久锁定前置静态位：防覆盖、防静态页判空、防静态尾目录卸载位图页 */
        pcpu_dir_entry_t *dir = &g_pcpu.dirs[STATIC_TAIL_DIR];
        bitmap_set_range(PCPU_ALLOC_MAP(dir), 0U, STATIC_TAIL_BITS);
        bitmap_set_bit(PCPU_BOUND_MAP(dir), STATIC_TAIL_BITS - 1U);

        dir->free_bits = (uint16) (PCPU_BMAP_BITS - STATIC_TAIL_BITS);
        dir->first_free = (uint16) STATIC_TAIL_BITS;
        dir->high_water = (uint16) STATIC_TAIL_BITS;
        dir->contig_hint = dir->free_bits;
    }

    /* 3. 拷贝静态模板段初值到各核窗口头部 */
    for (uint32 cpu = 0U; cpu < nr_cpus; cpu++) {
        asm_mem_cpy((void *) pcpu_cpu_off_to_va(cpu, 0ULL),
                    (void *) _init_percpu_static_va,
                    PCPU_STATIC_SIZE);
    }

    /* 4. 配置 BSP（CPU 0）的 %gs 基址与偏移 0 自引用指针 */
    asm_wrmsr(GS_BASE_MSR, percpu_vbase);
    THIS_CCB->self = (void *) percpu_vbase;

    return TRUE;
}
