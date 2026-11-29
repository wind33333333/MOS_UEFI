#pragma once

/*
 * 单向依赖架构层头文件：
 * 由 x64/cpu.h 统一提供基础类型（uint8/uint16/uint32/uint64/boolean）
 * 以及 %gs 寻址原语（this_cpu_ptr / per_cpu_ptr / DEFINE_PER_CPU 等）。
 */
#include "../x64/cpu.h"

/* =========================================================================
 * 静态 Per-CPU 变量声明与定义宏（放于 kernel/x64/cpu.h）
 * ========================================================================= */

/* 置顶变量（专用于将 cpu_control_block_t 锁在偏移 0） */
#define PERCPU_FIRST            __attribute__((section(".percpu_first")))

/* 常规静态 Per-CPU 变量（同时支持定义与 extern 声明） */
#define PERCPU                  __attribute__((section(".percpu")))

/* 指定字节对齐（如 64 字节缓存行对齐） */
#define PERCPU_ALIGNED(align)   __attribute__((section(".percpu_aligned"), aligned(align)))

/* =========================================================================
 * 1. 核心架构常量定义
 * ========================================================================= */

/* 单核固定 Per-CPU 虚拟窗口大小：128 MB (1ULL << 27) */
#define PERCPU_WINDOW_SHIFT             27U
#define PERCPU_WINDOW_SIZE              (1ULL << PERCPU_WINDOW_SHIFT)

/* 最小分配粒度：8 字节（1 bit 代表 8 字节） */
#define PCPU_MIN_ALLOC_SHIFT            3U
#define PCPU_MIN_ALLOC_SIZE             (1U << PCPU_MIN_ALLOC_SHIFT)

/* 单次动态分配最大尺寸与最大对齐限制：32 KB（与 Linux 保持一致，避免切碎 256 KB 目录） */
#define PCPU_MAX_ALLOC_SIZE             (32U * 1024U)
#define PCPU_MAX_ALLOC_ALIGN            (32U * 1024U)

/* 全局窗口基址与系统最大逻辑核数（定义于 alloc_percpu.c 常驻 .bss） */
extern uint64 g_pcpu_vaddr_base;
extern uint32 g_pcpu_nr_cpus;

/* =========================================================================
 * 2. 子系统生命周期与动态分配接口
 * ========================================================================= */

/*
 * 阶段一初始化（memblock、ACPI 拓扑与内核页表 VMM 就绪后，Buddy 启动前调用）：
 *   vaddr_base     : Per-CPU 独立虚拟区域总基址（必须 4 KB 对齐，通常传 vm_layout.percpu_vaddr_start）
 *   template_vaddr : .data..percpu 静态初始模板高半区可读地址（__percpu_load；若无需初值拷贝可传 NULL）
 *   static_size    : 静态 .data..percpu 段总字节数（(uint64)__percpu_size，可为 0）
 *   nr_cpus        : 系统最大可能逻辑核心数（nr_possible_cpus）
 * 说明：
 *   1. 全程采用纯 4 KB 页映射，为每颗核心按本地 NUMA 节点向 memblock 申请并映射静态区所需 4 KB 页；
 *   2. 静态区末尾未用完的页内缝隙及所在 256 KB 目录剩余空间，将自动纳入动态分配器复用。
 * 返回：TRUE 成功，FALSE 参数非法或早期内存不足。
 */
boolean alloc_percpu_early_init(uint64 vaddr_base,
                                const void *template_vaddr,
                                uint64 static_size,
                                uint32 nr_cpus);

/* 为指定逻辑 CPU 核心写入 IA32_GS_BASE（BSP 与每个 AP 上线时各自调用一次） */
void alloc_percpu_setup_cpu_gs(uint32 cpu_id);

/* 阶段二激活（Buddy 页分配器初始化完成后调用，打开动态 alloc_percpu / free_percpu 开关） */
void alloc_percpu_dynamic_enable(void);

/*
 * 动态分配全核清零后的 Per-CPU 变量（返回相对 %gs 的非零偏移指针，失败返回 NULL）：
 *   size  : 请求字节数（1 .. PCPU_MAX_ALLOC_SIZE）
 *   align : 对齐字节数（0 表示默认 8 B；非 0 必须为 2 的幂且 <= PCPU_MAX_ALLOC_ALIGN）
 * 约束：禁止在硬中断上下文调用（内部需申请 Buddy 页及执行页表映射）。
 */
void *alloc_percpu_align(uint64 size, uint64 align);

/* 按类型自然对齐分配的便捷宏（__alignof__ 为 GCC 内建关键字，用法同 sizeof） */
#define alloc_percpu(type) \
    ((type *)alloc_percpu_align((uint64)sizeof(type), (uint64)__alignof__(type)))

/* 释放动态 Per-CPU 变量（带越界、未对齐、重复释放、对象内部野指针及静态区误释放拦截） */
void free_percpu(void *ptr);

/* 运行时统计快照结构体 */
typedef struct pcpu_stats_t {
    uint32 nr_cpus;            /* 系统最大逻辑核数 */
    uint32 static_4k_pages;    /* 单核口径下静态区由 memblock 映射的 4 KB 页数 */
    uint32 active_dirs;        /* 当前激活（持有 2 张 4 KB 位图页）的 256 KB 目录数 */
    uint32 populated_4k_pages; /* 单核口径下动态区由 Buddy 按需挂载的 4 KB 页数 */
    uint64 static_end_off;     /* 静态区结束偏移（即动态区可分配的最低字节偏移） */
    uint64 total_alloc_bytes;  /* 单核口径下当前活跃动态对象总字节数（8 B 向上对齐） */
} pcpu_stats_t;

void alloc_percpu_get_stats(pcpu_stats_t *out_stats);

/* =========================================================================
 * 3. 平台底层适配钩子（由 alloc_percpu.c 与 alloc_percpu_init.c 实现）
 * ========================================================================= */

/* 查询逻辑 CPU 所属的逻辑 NUMA 节点 ID */
extern uint32  pcpu_arch_cpu_to_node(uint32 cpu_id);

/* 早期 memblock 按 NUMA 节点分配物理内存（仅在开机阶段由 alloc_percpu_init.c 调用） */
extern uint64  pcpu_arch_memblock_alloc_node(uint64 size, uint64 align, uint32 node_id);

/* Buddy 按 NUMA 节点分配 / 归还 1 张 4 KB (order-0) 物理页 */
extern uint64  pcpu_arch_buddy_alloc_page_node(uint32 node_id);
extern void    pcpu_arch_buddy_free_page(uint64 phys_addr);

/* 物理地址 <-> 直接映射线性虚拟地址互转 */
extern void   *pcpu_arch_phys_to_virt(uint64 phys_addr);
extern uint64  pcpu_arch_virt_to_phys(const void *virt_addr);

/* 纯 4 KB 页表映射与解除映射（解除映射仅清 PTE 返回原物理地址，不立即发跨核 IPI） */
extern boolean pcpu_arch_vmm_map_4k(uint64 vaddr, uint64 phys_addr);
extern uint64  pcpu_arch_vmm_unmap_4k(uint64 vaddr);

/* 向全系统所有在线 CPU 发起批量 TLB 刷新（用于空页回收前的硬件一致性保障） */
extern void    pcpu_arch_tlb_shootdown_all(void);

/* 并发同步锁（不关本地中断的自旋锁或互斥锁，防止持锁发 TLB Shootdown IPI 死锁） */
extern void    pcpu_arch_lock(void);
extern void    pcpu_arch_unlock(void);

/* 告警日志输出回调 */
extern void    pcpu_arch_log_warn(const char *msg, uint64 arg1, uint64 arg2);

