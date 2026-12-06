#pragma once

#include "buddy.h"
#include "slub.h"

/* =========================================================================
 * PMM 统一物理页帧门面（静态预测分支，零函数指针开销）
 *
 * 分层定位：
 *   1. 物理页帧统一接口（pmm_alloc_pages* / pmm_free_pages，以 uint64 paddr 交互）：
 *      面向 VMM、Per-CPU、早期驱动等跨启动阶段子系统。Buddy 上线前自动走 memblock，
 *      Buddy 上线后无缝切到 NUMA Buddy + PCP，上层彻底与 memblock 解耦。
 *   2. 页描述符原生接口（buddy_alloc_pages_node / alloc_pages / buddy_free_pages）：
 *      面向 SLUB、页缓存等纯运行期且重度依赖 page_t* 的子系统，零 paddr 来回转换。
 * ========================================================================= */

/* 查询 Buddy 物理页分配器是否已正式上线接管 */
boolean pmm_is_buddy_ready(void);

/*
 * 通知 PMM 门面切换至 Buddy 模式：
 * 仅在 buddy_system_init() 完成全部 Zone 交接后、AP 启动前的单核阶段调用一次。
 */
void pmm_mark_buddy_ready(void);

/*
 * 按 NUMA 节点申请 2^order 张物理连续 4 KB 页：
 *   order      : 阶数（0 = 4 KB, 9 = 2 MB, 10 = 4 MB）
 *   target_nid : 目标逻辑 NUMA 节点号（不指定时传 NUMA_NO_NODE）
 * 返回：物理页起始裸地址（4 KB 对齐），OOM 或参数非法返回 0ULL。
 */
uint64 pmm_alloc_node(uint32 order, uint8 target_nid);

/*
 * 归还由 pmm_alloc_pages* 申请的物理页块：
 *   paddr : 物理页起始裸地址（传 0ULL 安全忽略）
 *   order : 阶数（仅在 memblock 早期阶段用于计算回收字节数；Buddy 阶段自动从 page_t 读取）
 */
void pmm_free(uint64 paddr, uint32 order);

/* 无 NUMA 亲和性要求的便捷封装（Buddy 阶段默认走当前核本地 PCP） */
static inline uint64 pmm_alloc(uint32 order) {
    return pmm_alloc_node(order, NUMA_NO_NODE);
}

/* 申请并清零指定 NUMA 节点的 2^order 张物理页（通过高半区直接映射清零） */
static inline uint64 pmm_zalloc_node(uint32 order, uint8 target_nid) {
    uint64 paddr = pmm_alloc_node(order, target_nid);
    if (paddr != 0ULL) {
        asm_mem_set(pa_to_va(paddr), 0, PAGE_4K_SIZE << order);
    }
    return paddr;
}

/* 申请并清零 2^order 张物理页 */
static inline uint64 pmm_zalloc(uint32 order) {
    return pmm_zalloc_node(order, NUMA_NO_NODE);
}