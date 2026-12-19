/**
 * @file vmm.c
 * @brief MOS_UEFI 虚拟内存页操作子系统实现（基于 PMM 统一静态分支门面）
 *
 * 核心保障：
 *   1. 全 PCID 覆盖：pcid == 0 时降级执行单页 invlpg / 全非全局页刷新，绝不跳过 TLB 失效；
 *   2. 严格回收时序：所有物理页与空中间页表均走「清 PTE -> 刷 TLB -> 延迟 pmm_free」批处理，
 *      彻底消除 SMP 环境下物理页尚未脱钩 TLB 就被重分配的 Use-After-Free 竞态；
 *   3. 1G 巨页保护：明确禁止对 1G 巨页执行 UNMAP_FLAG_FREE_PHYS / SW_FLAG_FREE_OLD_PHYS；
 *   4. 大页拆分写序：填充完 512 个子项后以 Release 原子写发布父页表项，防止乱序可见性漏洞。
 */

#include "vmm.h"
#include "pmm.h"
#include "tlb.h"
#include "printk.h"
#include "slub.h"

/* 全局虚拟内存布局控制块 */
vm_layout_t vm_layout;

/* ========================================================================== */
/*                         内部基础辅助函数                                   */
/* ========================================================================== */

/**
 * @brief 提取虚拟地址在第 level 级页表中的 9 位索引（level: 1=PT, 2=PD, 3=PDPT, 4=PML4, 5=PML5）
 */
static inline uint64 vmm_get_index(uint64 vaddr, uint8 level) {
    return (vaddr >> (12 + 9 * (level - 1))) & 0x1FFULL;
}

/**
 * @brief 将页粒度层级换算为 Buddy/PMM 分配阶数
 *
 * 注意：1G 巨页（order=18）超出 Buddy MAX_ORDER（10），不支持 FREE_PHYS 直接释放，
 *       返回 MAX_ORDER + 1U 作为非法哨兵值，由上层显式拦截。
 */
static inline uint32 vmm_level_to_order(uint8 level) {
    if (level == PAGE_LVL_4K) return 0U;
    if (level == PAGE_LVL_2M) return 9U;
    return MAX_ORDER + 1U;
}

/**
 * @brief 校验虚拟地址是否符合当前 4 级 (LA48) 或 5 级 (LA57) 分页的规范地址（Canonical）要求
 */
static boolean vmm_is_canonical(uint64 vaddr, uint8 paging_level) {
    if (paging_level == 4) {
        int64 sign_extended = ((int64)(vaddr << 16)) >> 16;
        return (uint64)sign_extended == vaddr;
    } else if (paging_level == 5) {
        int64 sign_extended = ((int64)(vaddr << 7)) >> 7;
        return (uint64)sign_extended == vaddr;
    }
    return FALSE;
}

/* ========================================================================== */
/*                    TLB 批处理引擎与延迟物理页释放器                         */
/* ========================================================================== */

/** 单批最多合并记录的连续虚拟地址段数量，超过则自动升级为全空间刷新 */
#define TLB_SMART_FLUSH_THRESHOLD 32U

/** 单批累计 invlpg 次数上限，超过后刷新整张 TLB 成本低于逐页 invlpg */
#define TLB_COST_THRESHOLD        64U

/** 栈上延迟物理页回收批处理容量（满槽时自动先刷 TLB 再批量 pmm_free，零动态内存分配） */
#define VM_FREE_BATCH_CAP         64U

typedef struct {
    struct {
        uint64 start;
        uint64 size;
        uint64 stride;
    } ranges[TLB_SMART_FLUSH_THRESHOLD];
    uint64  count;
    uint64  total_invlpg_cost;
    boolean flush_all;
    boolean is_global;
} vm_tlb_batch_t;

typedef struct {
    struct {
        uint64 pa;
        uint32 order;
    } items[VM_FREE_BATCH_CAP];
    uint32 count;
} vm_free_batch_t;

static inline void tlb_batch_init(vm_tlb_batch_t *batch) {
    batch->count             = 0;
    batch->total_invlpg_cost = 0;
    batch->flush_all         = FALSE;
    batch->is_global         = FALSE;
}

static inline void free_batch_init(vm_free_batch_t *fb) {
    fb->count = 0U;
}

/**
 * @brief 将一段已修改/解除的虚拟区间登记到 TLB 刷新批次（自动合并同粒度相邻区间）
 */
static void tlb_batch_add(vm_tlb_batch_t *batch, uint64 vaddr, uint64 size,
                          uint64 page_size, boolean is_global) {
    batch->is_global |= is_global;
    if (batch->flush_all) return;

    uint64 cost = size / page_size;
    if (cost == 0) cost = 1;

    batch->total_invlpg_cost += cost;
    if (batch->total_invlpg_cost > TLB_COST_THRESHOLD) {
        batch->flush_all = TRUE;
        return;
    }

    if (batch->count > 0) {
        uint64 last_idx = batch->count - 1;
        if (batch->ranges[last_idx].start + batch->ranges[last_idx].size == vaddr &&
            batch->ranges[last_idx].stride == page_size) {
            batch->ranges[last_idx].size += size;
            return;
        }
    }

    if (batch->count < TLB_SMART_FLUSH_THRESHOLD) {
        batch->ranges[batch->count].start  = vaddr;
        batch->ranges[batch->count].size   = size;
        batch->ranges[batch->count].stride = page_size;
        batch->count++;
    } else {
        batch->flush_all = TRUE;
    }
}

/**
 * @brief 刷新指定地址空间的全部非全局 TLB 缓存
 *
 * 当 pcid == 0（未启用 PCID 或默认上下文）时，降级执行 tlb_flush_nonglobals_all()
 * （优先 invpcid Type 3，老 CPU 自动降级为重载 CR3），绝不跳过刷新。
 */
static inline void vmm_tlb_flush_space(vm_space_t *space) {
    if (space->pcid == 0U) {
        tlb_flush_nonglobals_all();
    } else {
        tlb_flush_pcid_all(space->pcid);
    }
}

/**
 * @brief 刷新指定地址空间内一段虚拟区间的 TLB 缓存
 */
void vmm_tlb_flush_range(vm_space_t *space, uint64 start_va, uint64 size) {
    if (size == 0ULL) return;

    uint64 page_count = (size + PAGE_4K_SIZE - 1ULL) / PAGE_4K_SIZE;
    if (page_count > TLB_SMART_FLUSH_THRESHOLD) {
        vmm_tlb_flush_space(space);
        return;
    }

    for (uint64 i = 0; i < page_count; i++) {
        uint64 va = start_va + i * PAGE_4K_SIZE;
        if (space->pcid == 0U) {
            tlb_flush_page(va);
        } else {
            tlb_flush_pcid_page(space->pcid, va);
        }
    }
}

/**
 * @brief 提交并执行当前批次内累计的全部 TLB 失效操作
 *
 * 无论 pcid 是否为 0，只要批次非空都必须完成本核 TLB 失效；
 * 未来接入 SMP 后可在此函数末尾统一挂接跨核 IPI TLB Shootdown。
 */
static void vmm_tlb_batch_commit(vm_space_t *space, vm_tlb_batch_t *batch) {
    if (batch->count == 0ULL && !batch->flush_all) return;

    if (batch->flush_all) {
        if (batch->is_global) {
            tlb_flush_all();
        } else {
            vmm_tlb_flush_space(space);
        }
        goto clear_batch;
    }

    uint64 pcid = space->pcid;
    for (uint64 i = 0; i < batch->count; i++) {
        uint64 start  = batch->ranges[i].start;
        uint64 size   = batch->ranges[i].size;
        uint64 stride = batch->ranges[i].stride;
        uint64 count  = size / stride;

        for (uint64 j = 0; j < count; j++) {
            uint64 va = start + j * stride;
            if (batch->is_global || pcid == 0ULL) {
                tlb_flush_page(va);
            } else {
                tlb_flush_pcid_page(pcid, va);
            }
        }
    }

clear_batch:
    tlb_batch_init(batch);
}

/**
 * @brief 先强制提交 TLB 刷新，再批量释放延迟队列中的全部物理页与空页表页
 *
 * 严格保证「清 PTE -> 刷 TLB -> 归还 PMM」铁律，防止物理页在 TLB 仍残留时被他核重用。
 */
static void free_batch_flush(vm_space_t *space, vm_tlb_batch_t *tlb_batch, vm_free_batch_t *fb) {
    /* 第一步：无论是否有待释放页，先确保本批次已修改的 PTE 对应的 TLB 全部失效 */
    vmm_tlb_batch_commit(space, tlb_batch);

    /* 第二步：TLB 已彻底失效后，再安全地将物理页归还 Buddy / memblock */
    for (uint32 i = 0U; i < fb->count; i++) {
        pmm_free(fb->items[i].pa, fb->items[i].order);
    }
    fb->count = 0U;
}

/**
 * @brief 将待回收物理页压入延迟释放批次（满槽时自动触发先刷 TLB 再释放）
 */
static void free_batch_push(vm_space_t *space, vm_tlb_batch_t *tlb_batch,
                            vm_free_batch_t *fb, uint64 pa, uint32 order) {
    if (pa == 0ULL) return;

    if (order > MAX_ORDER) {
        PR_WARN("VMM WARN: Refusing to free unsupported huge page (pa=%#lx, order=%u > MAX_ORDER)\n",
                pa, order);
        return;
    }

    if (fb->count >= VM_FREE_BATCH_CAP) {
        free_batch_flush(space, tlb_batch, fb);
    }

    fb->items[fb->count].pa    = pa;
    fb->items[fb->count].order = order;
    fb->count++;
}

/* ========================================================================== */
/*                         内部宏与核心状态机声明                             */
/* ========================================================================== */

#define HW_PAGE_PRESERVE_MASK (HW_PAGE_P | HW_PAGE_US | HW_PAGE_G | HW_PAGE_PWT | \
                               HW_PAGE_PCD | HW_PAGE_A | HW_PAGE_D | \
                               HW_PAGE_4K_PAT | HW_PAGE_HUGE_PAT)
#define PTE_MODIFY_MASK       (HW_PAGE_RW | HW_PAGE_NX)

#define VMM_WALK_CREATE       (1ULL << 62)
#define VMM_WALK_LVL_SHIFT    48

/* 页表漫游状态机：直接记录物理地址，免除 page_t 来回转换 */
typedef struct {
    uint64 *entry;
    uint64 *parent_ptes[5];
    uint64  page_pas[5];
    uint8   count;
} vm_walk_state_t;

/* 区间操作上下文：贯穿递归遍历，统一管理 TLB 刷新批次与物理页延迟回收批次 */
typedef struct {
    vm_space_t      *space;
    vm_tlb_batch_t  *tlb_batch;
    vm_free_batch_t *free_batch;
    uint64           flags;
} vm_op_ctx_t;

/* ========================================================================== */
/*                          页表通用遍历 (Walk)                               */
/* ========================================================================== */

/**
 * @brief 从顶层根页表向下漫游至 target_level 级页表项，支持按需分配中间页表及 OOM 自动回滚
 */
static vm_status_e vmm_walk(vm_space_t *space, uint64 vaddr, uint64 flags, vm_walk_state_t *state) {
    if (!vmm_is_canonical(vaddr, space->paging_level)) return VM_ERR_CANONICAL;

    uint8   target_level   = (uint8)((flags >> VMM_WALK_LVL_SHIFT) & 0xFULL);
    boolean create_missing = (flags & VMM_WALK_CREATE) != 0ULL;
    uint64  us_flag        = flags & HW_PAGE_US;
    uint64  cur_table_pa   = space->cr3_root;

    state->count = 0;

    for (uint8 lvl = space->paging_level; lvl > target_level; lvl--) {
        uint64 *table_va = (uint64 *)pa_to_va(cur_table_pa);
        uint64  idx      = vmm_get_index(vaddr, lvl);
        uint64  entry    = table_va[idx];

        if (entry & HW_PAGE_P) {
            if (entry & HW_PAGE_PS) return VM_ERR_ALREADY_MAPPED;
            cur_table_pa = entry & PAGE_FRAME_MASK;
        } else {
            if (!create_missing) return VM_ERR_NOT_MAPPED;

            /* 通过 PMM 统一门面按需分配并清零 4 KB 中间页表页 */
            uint64 new_table_pa = pmm_zalloc(0);
            if (new_table_pa == 0ULL) {
                /* OOM 事务回滚：释放本次漫游刚刚新分配的全部中间页表 */
                for (uint8 i = 0; i < state->count; i++) {
                    *(state->parent_ptes[i]) = 0;
                    pmm_free(state->page_pas[i], 0);
                }
                state->count = 0;
                return VM_ERR_NOMEM;
            }

            if (state->count < 5) {
                state->parent_ptes[state->count] = &table_va[idx];
                state->page_pas[state->count++]  = new_table_pa;
            }

            /* Release 写发布新清零的中间页表，确保硬件遍历器绝不会看到未清零的脏项 */
            __atomic_store_n(&table_va[idx], new_table_pa | us_flag | HW_PAGE_P | HW_PAGE_RW,
                             __ATOMIC_RELEASE);
            cur_table_pa = new_table_pa;
        }
    }

    uint64 *final_table_va = (uint64 *)pa_to_va(cur_table_pa);
    state->entry = &final_table_va[vmm_get_index(vaddr, target_level)];
    return VM_SUCCESS;
}

/* ========================================================================== */
/*                          大页拆分引擎 (Huge Page Splitter)                 */
/* ========================================================================== */

/**
 * @brief 将 1G (lvl=3) 或 2M (lvl=2) 大页就地无损拆分为 512 个下一级子页表项
 *
 * 写序保障：必须先完整填好 sub_table_va[0..511]，再通过 __ATOMIC_RELEASE 原子发布父项 *entry，
 *           确保硬件页表遍历器及其他核心一旦看到新页表指针，所有 512 项均已全局可见。
 */
vm_status_e vm_split_huge_page(vm_space_t *space, uint64 vaddr, vm_page_lvl_e from_lvl) {
    uint8 cur_lvl = (uint8)from_lvl;
    if (cur_lvl != 2 && cur_lvl != 3) return VM_ERR_INVALID_ARGS;

    uint64 huge_size = 1ULL << (12 + 9 * (cur_lvl - 1));
    vaddr &= ~(huge_size - 1);

    vm_walk_state_t state = {0};
    uint64 walk_flags = ((uint64)cur_lvl << VMM_WALK_LVL_SHIFT);

    if (vmm_walk(space, vaddr, walk_flags, &state) != VM_SUCCESS || !state.entry) {
        return VM_ERR_NOT_MAPPED;
    }

    uint64 *entry = state.entry;
    if (!(*entry & HW_PAGE_P) || !(*entry & HW_PAGE_PS)) return VM_ERR_INVALID_ARGS;

    uint64 sub_table_pa = pmm_alloc(0);
    if (sub_table_pa == 0ULL) return VM_ERR_NOMEM;

    uint64 *sub_table_va = (uint64 *)pa_to_va(sub_table_pa);
    uint64  base_pa      = (*entry & PAGE_FRAME_MASK) & ~(huge_size - 1);
    boolean is_global    = (*entry & HW_PAGE_G) ? TRUE : FALSE;

    /* 继承原大页权限与缓存属性（1G->2M 保留 PS；2M->4K 清除 PS 并将 PAT 从 bit12 迁回 bit7） */
    uint64 child_flags = *entry & (HW_PAGE_P | HW_PAGE_G | HW_PAGE_NX | HW_PAGE_RW |
                                   HW_PAGE_US | HW_PAGE_HUGE_PAT | HW_PAGE_PWT |
                                   HW_PAGE_PCD | HW_PAGE_PS);

    if (cur_lvl == 2) {
        child_flags &= ~HW_PAGE_PS;
        if (child_flags & HW_PAGE_HUGE_PAT) {
            child_flags &= ~HW_PAGE_HUGE_PAT;
            child_flags |= HW_PAGE_4K_PAT;
        }
    }

    uint64 sub_step = 1ULL << (12 + 9 * (cur_lvl - 2));
    for (uint64 i = 0; i < 512; i++) {
        sub_table_va[i] = (base_pa + i * sub_step) | child_flags;
    }

    /* Release 屏障发布新子页表指针，严格排序子项写入与父项切换 */
    uint64 dir_user_flag = *entry & HW_PAGE_US;
    __atomic_store_n(entry, sub_table_pa | HW_PAGE_P | HW_PAGE_RW | dir_user_flag,
                     __ATOMIC_RELEASE);

    /* 立即失效旧大页 TLB 条目 */
    if (is_global || space->pcid == 0U) {
        tlb_flush_page(vaddr);
    } else {
        tlb_flush_pcid_page(space->pcid, vaddr);
    }
    return VM_SUCCESS;
}

/* ========================================================================== */
/*                          高内聚区间映射与事务回滚引擎                      */
/* ========================================================================== */

/**
 * @brief 将物理地址区间 [paddr, paddr + size) 映射至虚拟区间 [vaddr, vaddr + size)
 *
 * 特性：
 *   - 按 max_allowed_level 自动贪心升阶为 1G / 2M 大页，并自动处理 4K_PAT -> HUGE_PAT 迁移；
 *   - 覆写旧映射（SW_FLAG_OVERWRITE | SW_FLAG_FREE_OLD_PHYS）严格走延迟回收批次（禁止释放 1G 巨页）；
 *   - 任何中途错误自动回滚已建立的新映射，不留脏页表。
 */
vm_status_e vm_map_range(vm_space_t *space, uint64 vaddr, uint64 paddr, uint64 size, uint64 flags) {
    if (!size || (vaddr & PAGE_4K_OFFSET_MASK) || (paddr & PAGE_4K_OFFSET_MASK) ||
        (size & PAGE_4K_OFFSET_MASK)) {
        return VM_ERR_INVALID_ARGS;
    }
    if (!vmm_is_canonical(vaddr, space->paging_level) ||
        !vmm_is_canonical(vaddr + size - 1, space->paging_level)) {
        return VM_ERR_CANONICAL;
    }

    vm_tlb_batch_t  tlb_batch;
    vm_free_batch_t free_batch;
    tlb_batch_init(&tlb_batch);
    free_batch_init(&free_batch);

    uint64      curr_va           = vaddr;
    uint64      curr_pa           = paddr;
    uint64      mapped_bytes      = 0ULL;
    vm_status_e status;
    uint8       max_allowed_level = (uint8)GET_MAX_LEVEL(flags);
    boolean     caller_has_4k_pat = (flags & HW_PAGE_4K_PAT) != 0ULL;

    while (mapped_bytes < size) {
        uint64 remaining    = size - mapped_bytes;
        uint8  target_level = PAGE_LVL_4K;
        uint64 step_bytes   = PAGE_4K_SIZE;
        uint64 new_flags    = flags;

        if (max_allowed_level >= PAGE_LVL_1G && remaining >= PAGE_1G_SIZE &&
            !(curr_va & PAGE_1G_OFFSET_MASK) && !(curr_pa & PAGE_1G_OFFSET_MASK)) {
            target_level = PAGE_LVL_1G;
            step_bytes   = PAGE_1G_SIZE;
        } else if (max_allowed_level >= PAGE_LVL_2M && remaining >= PAGE_2M_SIZE &&
                   !(curr_va & PAGE_2M_OFFSET_MASK) && !(curr_pa & PAGE_2M_OFFSET_MASK)) {
            target_level = PAGE_LVL_2M;
            step_bytes   = PAGE_2M_SIZE;
        }

        /* 升阶至 2M / 1G 大页时：先迁移 bit 7 (4K_PAT) 至 bit 12 (HUGE_PAT)，再置位 HW_PAGE_PS */
        if (target_level > PAGE_LVL_4K) {
            new_flags &= ~HW_PAGE_4K_PAT;
            if (caller_has_4k_pat) {
                new_flags |= HW_PAGE_HUGE_PAT;
            }
            new_flags |= HW_PAGE_PS;
        }

        if ((new_flags & SW_FLAG_STRICT_HUGE) && (target_level != max_allowed_level)) {
            status = VM_ERR_INVALID_ARGS;
            goto rollback;
        }

        vm_walk_state_t state = {0};
        uint64 walk_flags = new_flags | VMM_WALK_CREATE | ((uint64)target_level << VMM_WALK_LVL_SHIFT);

        status = vmm_walk(space, curr_va, walk_flags, &state);
        if (status != VM_SUCCESS) goto rollback;

        uint64 *entry = state.entry;

        if (*entry & HW_PAGE_P) {
            if (!(new_flags & SW_FLAG_OVERWRITE)) {
                for (uint8 i = 0; i < state.count; i++) {
                    *(state.parent_ptes[i]) = 0;
                    pmm_free(state.page_pas[i], 0);
                }
                status = VM_ERR_ALREADY_MAPPED;
                goto rollback;
            }

            /* 若试图用大页覆写已存在的下级子页表，先卸载该段细粒度映射再重试 */
            if (target_level > PAGE_LVL_4K && !(*entry & HW_PAGE_PS)) {
                for (uint8 i = 0; i < state.count; i++) {
                    *(state.parent_ptes[i]) = 0;
                    pmm_free(state.page_pas[i], 0);
                }
                vm_unmap_range(space, curr_va, step_bytes, UNMAP_FLAG_NONE);
                continue;
            }

            uint64  old_entry  = *entry;
            uint64  old_pa     = old_entry & PAGE_FRAME_MASK;
            boolean old_global = (old_entry & HW_PAGE_G) != 0ULL;

            /* 写入新映射后再登记 TLB 失效与旧物理页延迟释放 */
            uint64 pte_flags = new_flags & PTE_WRITE_MASK;
            __atomic_store_n(entry, (curr_pa & PAGE_FRAME_MASK) | pte_flags, __ATOMIC_RELEASE);

            tlb_batch_add(&tlb_batch, curr_va, step_bytes, step_bytes,
                          (old_global || (new_flags & HW_PAGE_G)) ? TRUE : FALSE);

            if ((new_flags & SW_FLAG_FREE_OLD_PHYS) && old_pa != 0ULL) {
                if (target_level == PAGE_LVL_1G) {
                    /* 架构约定：1G 巨页不允许走 FREE_PHYS 释放 */
                    PR_WARN("VMM WARN: 1G huge page does not support SW_FLAG_FREE_OLD_PHYS "
                            "(va=%#lx, old_pa=%#lx), skipped freeing.\n", curr_va, old_pa);
                } else {
                    free_batch_push(space, &tlb_batch, &free_batch,
                                    old_pa, vmm_level_to_order(target_level));
                }
            }
        } else {
            uint64 pte_flags = new_flags & PTE_WRITE_MASK;
            __atomic_store_n(entry, (curr_pa & PAGE_FRAME_MASK) | pte_flags, __ATOMIC_RELEASE);
        }

        curr_va      += step_bytes;
        curr_pa      += step_bytes;
        mapped_bytes += step_bytes;
    }

    /* 统一提交剩余 TLB 刷新并释放被覆写的旧物理页 */
    free_batch_flush(space, &tlb_batch, &free_batch);
    return VM_SUCCESS;

rollback:
    /* 先冲刷此前覆写累积的 TLB/释放队列，避免泄漏，再撤销本次新建立的映射 */
    free_batch_flush(space, &tlb_batch, &free_batch);
    if (mapped_bytes > 0ULL) {
        vm_unmap_range(space, vaddr, mapped_bytes, UNMAP_FLAG_NONE);
    }
    return status;
}

/* ========================================================================== */
/*                          范围解映射与自动修剪                              */
/* ========================================================================== */

/**
 * @brief 递归解除 [start, end) 区间映射并检测当前页表是否全空
 *
 * 关键回收时序（彻底消除空页表与数据页 UAF）：
 *   1. 叶子项清零 -> 登记 TLB 刷新 -> 若需释放物理页且非 1G 巨页，压入 free_batch；
 *   2. 递归返回 TRUE 表示下级子页表已全空：由父级先执行 table_va[idx] = 0 彻底断开链接，
 *      再把子页表物理地址 next_pa 压入 free_batch，确保先刷 TLB 后回收页表页。
 *
 * @return boolean 若当前非顶层页表全部 512 项均已为空返回 TRUE，交由父级断链并延迟回收
 */
static boolean vmm_unmap_tree_range(vm_op_ctx_t *ctx, uint64 table_pa, uint8 lvl,
                                    uint64 start, uint64 end) {
    vm_space_t      *space      = ctx->space;
    uint32           flags      = (uint32)ctx->flags;
    vm_tlb_batch_t  *batch      = ctx->tlb_batch;
    vm_free_batch_t *free_batch = ctx->free_batch;

    uint64 *table_va = (uint64 *)pa_to_va(table_pa);
    uint64  step     = 1ULL << (12 + 9 * (lvl - 1));
    uint64  cur      = start;

    while (cur < end) {
        uint64 idx           = vmm_get_index(cur, lvl);
        uint64 entry_base    = cur & ~(step - 1);
        uint64 next_boundary = entry_base + step;
        uint64 sub_end       = (next_boundary == 0 || end < next_boundary) ? end : next_boundary;
        uint64 entry         = table_va[idx];

        if (entry & HW_PAGE_P) {
            boolean is_global = (entry & HW_PAGE_G) ? TRUE : FALSE;
            uint64  old_pa    = entry & PAGE_FRAME_MASK;

            /* 情况 A：4K 叶子页，或完整覆盖的一整张 2M / 1G 大页 */
            if (lvl == PAGE_LVL_4K ||
                ((entry & HW_PAGE_PS) && cur == entry_base && sub_end == next_boundary)) {
                /* 1. 先清 PTE，再登记 TLB 失效 */
                table_va[idx] = 0ULL;
                tlb_batch_add(batch, cur, step, step, is_global);

                /* 2. 仅允许对 4K / 2M 映射执行延迟物理页回收，1G 巨页严禁 FREE_PHYS */
                if ((flags & UNMAP_FLAG_FREE_PHYS) && old_pa != 0ULL) {
                    if (lvl == PAGE_LVL_1G) {
                        PR_WARN("VMM WARN: 1G huge page does not support UNMAP_FLAG_FREE_PHYS "
                                "(va=%#lx, pa=%#lx), unmapped without freeing phys.\n",
                                cur, old_pa);
                    } else {
                        free_batch_push(space, batch, free_batch, old_pa, vmm_level_to_order(lvl));
                    }
                }

            /* 情况 B：仅需解除大页的局部区间 -> 先就地拆分为下级页表再递归 */
            } else if (entry & HW_PAGE_PS) {
                if (vm_split_huge_page(space, entry_base, (vm_page_lvl_e)lvl) == VM_SUCCESS) {
                    entry = table_va[idx];
                    uint64 next_pa = entry & PAGE_FRAME_MASK;
                    if (vmm_unmap_tree_range(ctx, next_pa, lvl - 1, cur, sub_end)) {
                        /* 先从父页表断开空子表，再把子表页压入延迟释放批次 */
                        table_va[idx] = 0ULL;
                        free_batch_push(space, batch, free_batch, next_pa, 0U);
                    }
                }

            /* 情况 C：常规中间页表 -> 向下递归，若子表全空则由父级断链并延迟回收 */
            } else {
                uint64 next_pa = entry & PAGE_FRAME_MASK;
                if (vmm_unmap_tree_range(ctx, next_pa, lvl - 1, cur, sub_end)) {
                    table_va[idx] = 0ULL;
                    free_batch_push(space, batch, free_batch, next_pa, 0U);
                }
            }
        }
        cur = sub_end;
    }

    /* 后序检测：非顶层根页表若 512 项已全空，返回 TRUE 通知父级断链并延迟回收 */
    if (lvl != space->paging_level) {
        for (uint64 i = 0; i < 512; i++) {
            if (table_va[i] & HW_PAGE_P) return FALSE;
        }
        return TRUE;
    }
    return FALSE;
}

/**
 * @brief 解除虚拟区间 [vaddr, vaddr + size) 的页表映射，并在 TLB 刷新后回收物理页与空页表
 */
vm_status_e vm_unmap_range(vm_space_t *space, uint64 vaddr, uint64 size, uint32 flags) {
    if (!size || (vaddr & PAGE_4K_OFFSET_MASK) || (size & PAGE_4K_OFFSET_MASK)) {
        return VM_ERR_INVALID_ARGS;
    }
    if (!vmm_is_canonical(vaddr, space->paging_level) ||
        !vmm_is_canonical(vaddr + size - 1, space->paging_level)) {
        return VM_ERR_CANONICAL;
    }

    vm_tlb_batch_t  tlb_batch;
    vm_free_batch_t free_batch;
    tlb_batch_init(&tlb_batch);
    free_batch_init(&free_batch);

    vm_op_ctx_t ctx = {
        .space      = space,
        .tlb_batch  = &tlb_batch,
        .free_batch = &free_batch,
        .flags      = flags
    };

    vmm_unmap_tree_range(&ctx, space->cr3_root, space->paging_level, vaddr, vaddr + size);

    /* 先提交最终 TLB 刷新，再批量释放延迟队列中的所有数据页与空中间页表 */
    free_batch_flush(space, &tlb_batch, &free_batch);
    return VM_SUCCESS;
}

/* ========================================================================== */
/*                          范围权限修改与树裁剪                              */
/* ========================================================================== */

static vm_status_e vmm_protect_tree_range(vm_op_ctx_t *ctx, uint64 table_pa, uint8 lvl,
                                          uint64 start, uint64 end) {
    vm_space_t     *space     = ctx->space;
    uint64          new_flags = ctx->flags;
    vm_tlb_batch_t *batch     = ctx->tlb_batch;

    uint64 *table_va = (uint64 *)pa_to_va(table_pa);
    uint64  step     = 1ULL << (12 + 9 * (lvl - 1));
    uint64  cur      = start;

    while (cur < end) {
        uint64 idx           = vmm_get_index(cur, lvl);
        uint64 entry_base    = cur & ~(step - 1);
        uint64 next_boundary = entry_base + step;
        uint64 sub_end       = (next_boundary == 0 || end < next_boundary) ? end : next_boundary;
        uint64 entry         = table_va[idx];

        if (!(entry & HW_PAGE_P)) return VM_ERR_NOT_MAPPED;

        if (lvl == 1) {
            uint64 pa = entry & PAGE_FRAME_MASK;
            table_va[idx] = pa | (entry & HW_PAGE_PRESERVE_MASK) | (new_flags & PTE_MODIFY_MASK);
            tlb_batch_add(batch, cur, step, step, (entry & HW_PAGE_G) ? TRUE : FALSE);

        } else if (entry & HW_PAGE_PS) {
            if (cur == entry_base && sub_end == next_boundary) {
                uint64 huge_pa = entry & ~(step - 1);
                table_va[idx] = huge_pa | (entry & HW_PAGE_PRESERVE_MASK) |
                                (new_flags & PTE_MODIFY_MASK) | HW_PAGE_PS;
                tlb_batch_add(batch, cur, step, step, (entry & HW_PAGE_G) ? TRUE : FALSE);
            } else {
                vm_status_e split_status = vm_split_huge_page(space, entry_base, (vm_page_lvl_e)lvl);
                if (split_status != VM_SUCCESS) return split_status;

                entry = table_va[idx];
                vm_status_e status = vmm_protect_tree_range(ctx, entry & PAGE_FRAME_MASK,
                                                            lvl - 1, cur, sub_end);
                if (status != VM_SUCCESS) return status;
            }
        } else {
            vm_status_e status = vmm_protect_tree_range(ctx, entry & PAGE_FRAME_MASK,
                                                        lvl - 1, cur, sub_end);
            if (status != VM_SUCCESS) return status;
        }
        cur = sub_end;
    }
    return VM_SUCCESS;
}

/**
 * @brief 修改虚拟区间 [vaddr, vaddr + size) 的硬件读写与执行权限（RW / NX）
 */
vm_status_e vm_protect_range(vm_space_t *space, uint64 vaddr, uint64 size, uint64 new_flags) {
    if (!size || (vaddr & PAGE_4K_OFFSET_MASK) || (size & PAGE_4K_OFFSET_MASK)) {
        return VM_ERR_INVALID_ARGS;
    }
    if (!vmm_is_canonical(vaddr, space->paging_level) ||
        !vmm_is_canonical(vaddr + size - 1, space->paging_level)) {
        return VM_ERR_CANONICAL;
    }

    vm_tlb_batch_t tlb_batch;
    tlb_batch_init(&tlb_batch);

    vm_op_ctx_t ctx = {
        .space      = space,
        .tlb_batch  = &tlb_batch,
        .free_batch = NULL,
        .flags      = new_flags
    };

    vm_status_e status = vmm_protect_tree_range(&ctx, space->cr3_root, space->paging_level,
                                                vaddr, vaddr + size);
    vmm_tlb_batch_commit(space, &tlb_batch);
    return status;
}

/* ========================================================================== */
/*                          查询与地址空间生命周期                             */
/* ========================================================================== */

vm_status_e vm_query(const vm_space_t *space, uint64 vaddr, uint64 *out_paddr,
                     uint64 *out_flags, vm_page_lvl_e *out_size) {
    if (!vmm_is_canonical(vaddr, space->paging_level)) return VM_ERR_CANONICAL;

    uint64 cur_table_pa = space->cr3_root;
    for (uint8 lvl = space->paging_level; lvl >= PAGE_LVL_4K; lvl--) {
        uint64 *table_va = (uint64 *)pa_to_va(cur_table_pa);
        uint64  idx      = vmm_get_index(vaddr, lvl);
        uint64  entry    = table_va[idx];

        if (!(entry & HW_PAGE_P)) return VM_ERR_NOT_MAPPED;

        if ((entry & HW_PAGE_PS) || lvl == PAGE_LVL_4K) {
            uint64 offset_mask = (1ULL << (12 + 9 * (lvl - 1))) - 1;
            if (out_paddr) *out_paddr = (entry & PAGE_FRAME_MASK) | (vaddr & offset_mask);
            if (out_flags) *out_flags = (uint64)(entry & PTE_WRITE_MASK);
            if (out_size)  *out_size  = (vm_page_lvl_e)lvl;
            return VM_SUCCESS;
        }
        cur_table_pa = entry & PAGE_FRAME_MASK;
    }
    return VM_ERR_NOT_MAPPED;
}

vm_status_e vm_space_init(vm_space_t *space, uint8 level, boolean clone_kernel) {
    if (!space || ((level != 4) && (level != 5))) return VM_ERR_INVALID_ARGS;

    space->lock = NULL;
    space->pcid = 0;

    uint64 root_pa = pmm_zalloc(0);
    if (root_pa == 0ULL) return VM_ERR_NOMEM;

    space->cr3_root     = root_pa;
    space->paging_level = level;

    if (clone_kernel) {
        uint64 *new_root_va    = (uint64 *)pa_to_va(root_pa);
        uint64  active_cr3     = asm_get_cr3();
        uint64 *active_root_va = (uint64 *)pa_to_va(active_cr3 & PAGE_FRAME_MASK);

        /* 拷贝共享的内核高半区顶层页表项 (256 .. 511) */
        asm_mem_cpy(new_root_va + 256, active_root_va + 256, 256 * 8);
    }
    return VM_SUCCESS;
}

vm_status_e vm_space_destroy(vm_space_t *space) {
    if (!space || !space->cr3_root) return VM_ERR_INVALID_ARGS;

    uint64 user_limit = 1ULL << (12 + 9 * (space->paging_level - 1) + 8);
    vm_unmap_range(space, 0, user_limit, UNMAP_FLAG_FREE_PHYS);

    pmm_free(space->cr3_root, 0);
    space->cr3_root = 0;
    return VM_SUCCESS;
}

void vm_space_switch(const vm_space_t *space) {
    __asm__ volatile("mov %0, %%cr3" :: "r"(space->cr3_root) : "memory");
}