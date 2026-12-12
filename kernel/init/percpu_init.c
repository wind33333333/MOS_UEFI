#include "cpu.h"
#include "msr.h"
#include "../mm/percpu.h"
#include "printk.h"

PERCPU_FIRST pcpu_entry_t pcpu_entry = {0};

/* =========================================================================
 * 静态 Per-CPU 区几何参数计算宏
 *   说明：链接脚本符号 _start_percpu_static / _end_percpu_static 仅在链接期确定地址，
 *         因此以下宏均为运行期常量表达式，不可用于 #if 条件编译。
 * ========================================================================= */

/** 静态区结束偏移向上对齐至 4 KB 页边界后的总字节数 */
#define STATIC_ALIGNED_4K   ((PCPU_STATIC_END_OFF + PCPU_PAGE_SIZE - 1ULL) & ~(PCPU_PAGE_SIZE - 1ULL))

/** 静态区总共跨越的 4 KB 物理页数量（至少为 1，因 PCPU_STATIC_END_OFF >= 8） */
#define STATIC_PAGES        ((uint32)(STATIC_ALIGNED_4K >> PCPU_PAGE_SHIFT))

/** 静态区落尾所在的目录下标，同时也是被静态区 100% 占满的前置目录数量 */
#define STATIC_TAIL_DIR     ((uint32)(PCPU_STATIC_END_OFF >> PCPU_BMAP_SPAN_SHIFT))

/** 静态区在尾目录中占用的 8 B 槽位数（0 表示静态区恰好填满整数个 256 KB 目录，无尾部零头） */
#define STATIC_TAIL_BITS    ((uint32)((PCPU_STATIC_END_OFF & (uint64)PCPU_BMAP_SPAN_MASK) >> PCPU_MIN_ALLOC_SHIFT))

/** 静态尾目录中需要挂载的最后一页页号（闭区间上界，仅在 STATIC_TAIL_BITS > 0 时有效） */
#define STATIC_TAIL_LAST_PG ((STATIC_PAGES - (STATIC_TAIL_DIR * PCPU_PAGES_PER_DIR)) - 1U)

/**
 * @brief 为指定逻辑 CPU 核心写入 IA32_GS_BASE MSR 寄存器
 *
 * 将该核的 Per-CPU 私有窗口起始虚拟地址写入 GS_BASE_MSR，
 * 随后内核即可通过 %gs:offset 单指令零偏移换算访问本核 Per-CPU 变量。
 * 兼容后续 AP 多核上线与 CPU 热插拔场景。
 *
 * @param cpu_id 目标逻辑 CPU 编号（须小于 cpu_topo.nr_possible_cpus）
 */
void percpu_setup_cpu_gs(uint32 logical_id) {
    if (logical_id >= cpu_topo.nr_possible_cpus) return;
    uint64 percpu_base = pcpu_cpu_off_to_va(logical_id, 0ULL);
    asm_wrmsr(GS_BASE_MSR, percpu_base);
    asm_wrmsr(KERNEL_GS_BASE_MSR, 0);
    this_cpu_write(&pcpu_entry.self,(void*)percpu_base);
}


/**
 * @brief 引导期静态 Per-CPU 子系统初始化
 *
 * 设计要点（依托 PMM 统一静态分支门面，直接复用运行期 pcpu_populate_range 与 pcpu_activate_dir）：
 *   1. 绕开 alloc_percpu_align 的 32 KB 尺寸上限与偏移 0 冲突，直接从偏移 0 挂载静态区；
 *   2. 被静态区 100% 占满的前置目录 [0, STATIC_TAIL_DIR) 无需激活双位图页，省去 8 KB/目录元数据开销；
 *   3. 若存在静态尾部零头，激活尾目录并永久锁定前置静态位，使尾目录剩余空间直接无缝并入动态分配池；
 *   4. 将编译期静态模板段初值拷贝至所有可能上线 CPU 的窗口头部，并配置 BSP（CPU 0）的 %gs 基址。
 *
 * @return boolean 初始化成功返回 TRUE，拓扑异常、静态区过大或物理内存不足返回 FALSE
 */
boolean percpu_static_init(void) {
    uint64 percpu_vbase = vm_layout.percpu_vaddr_start;
    uint32 nr_cpus      = cpu_topo.nr_possible_cpus;
    uint32 d;

    /* 0. 基础健壮性检查：CPU 数量合法，且静态区不得超过单核 128 MB 窗口的一半（64 MB） */
    if (nr_cpus == 0U || PCPU_STATIC_SIZE >= (PERCPU_WINDOW_SIZE >> 1)) {
        return FALSE;
    }

    /* 1. 挂载被静态区 100% 占满的前置目录 [0, STATIC_TAIL_DIR)（无需分配 8 KB 位图页） */
    for (d = 0U; d < STATIC_TAIL_DIR; d++) {
        if (!pcpu_populate_range(d, 0U, PCPU_PAGES_PER_DIR - 1U)) {
            PR_ERROR("percpu: failed to populate full static dir %u\n", d);
            return FALSE;
        }
    }

    /* 2. 若存在静态尾部零头（未填满整张 256 KB 目录），激活尾目录并与动态区统一管理 */
    if (STATIC_TAIL_BITS > 0U) {
        /* 2.1 激活静态尾目录：分配 8 KB 双位图页并推高 max_active_dir */
        if (!pcpu_activate_dir(STATIC_TAIL_DIR)) {
            PR_ERROR("percpu: failed to activate static tail dir %u\n", STATIC_TAIL_DIR);
            return FALSE;
        }

        /* 2.2 全核挂载静态尾目录所需的 4 KB 物理页 [0, STATIC_TAIL_LAST_PG] */
        if (!pcpu_populate_range(STATIC_TAIL_DIR, 0U, STATIC_TAIL_LAST_PG)) {
            PR_ERROR("percpu: failed to populate static tail dir %u\n", STATIC_TAIL_DIR);
            return FALSE;
        }

        /*
         * 2.3 永久锁定前置静态位 [0, STATIC_TAIL_BITS)：
         *     - alloc_map 置 1：防止后续动态分配覆盖静态变量，同时确保静态页永不被判空回收；
         *     - bound_map 末位置 1：作为静态区结束护栏，确保紧邻其后的首个动态对象在 free_percpu()
         *       执行野指针检测时不会被误判为对象内部指针；
         *     - 同步推进游标：使该目录剩余空间立即可走 O(1) Bump 极速路径。
         */
        pcpu_dir_entry_t *dir = &g_pcpu.dirs[STATIC_TAIL_DIR];
        bitmap_set_range(PCPU_ALLOC_MAP(dir), 0U, STATIC_TAIL_BITS);
        bitmap_set_bit(PCPU_BOUND_MAP(dir), STATIC_TAIL_BITS - 1U);

        dir->free_bits   = (uint16)(PCPU_BMAP_BITS - STATIC_TAIL_BITS);
        dir->first_free  = (uint16)STATIC_TAIL_BITS;
        dir->high_water  = (uint16)STATIC_TAIL_BITS;
        dir->contig_hint = dir->free_bits;
    }

    /* 3. 将编译期静态 Per-CPU 模板段初值完整拷贝到每个逻辑 CPU 窗口头部（偏移 0） */
    for (uint32 cpu = 0U; cpu < nr_cpus; cpu++) {
        asm_mem_cpy((void *)pcpu_cpu_off_to_va(cpu, 0ULL),
                    (void *)_init_percpu_static_va,
                    PCPU_STATIC_SIZE);
    }

    /* 4. 配置引导核 BSP（CPU 0）的 IA32_GS_BASE 及偏移 0 处 CCB 自引用指针 */
    percpu_setup_cpu_gs(0);

    return TRUE;
}