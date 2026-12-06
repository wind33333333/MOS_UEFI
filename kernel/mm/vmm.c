/**
 * @file vmm.c
 * @brief MOS_UEFI 虚拟内存页操作子系统实现（基于 PMM 统一静态分支门面）
 */

#include "vmm.h"
#include "pmm.h"
#include "tlb.h"
#include "printk.h"
#include "slub.h"

/* 全局内存布局图 */
vm_layout_t vm_layout;

/* ========================================================================== */
/*                         内部基础辅助函数                                   */
/* ========================================================================== */

static inline uint64 vmm_get_index(uint64 vaddr, uint8 level) {
    return (vaddr >> (12 + 9 * (level - 1))) & 0x1FFULL;
}

static inline uint32 vmm_level_to_order(uint8 level) {
    if (level == PAGE_LVL_1G) return 18U;
    if (level == PAGE_LVL_2M) return 9U;
    return 0U;
}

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
/*                         TLB 批处理引擎实现                                 */
/* ========================================================================== */

#define TLB_SMART_FLUSH_THRESHOLD 32
#define TLB_COST_THRESHOLD        64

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

static inline void tlb_batch_init(vm_tlb_batch_t *batch) {
    batch->count             = 0;
    batch->total_invlpg_cost = 0;
    batch->flush_all         = FALSE;
    batch->is_global         = FALSE;
}

static void tlb_batch_add(vm_tlb_batch_t *batch, uint64 vaddr, uint64 size,
                          uint64 page_size, boolean is_global) {
    if (batch->flush_all) return;

    uint64 cost = size / page_size;
    if (cost == 0) cost = 1;

    batch->is_global |= is_global;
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

void vmm_tlb_flush_range(vm_space_t *space, uint64 start_va, uint64 size) {
    if (size == 0 || space->pcid == 0) return;

    uint64 page_count = (size + PAGE_4K_SIZE - 1) / PAGE_4K_SIZE;
    if (page_count > TLB_SMART_FLUSH_THRESHOLD) {
        tlb_flush_pcid_all(space->pcid);
        return;
    }

    for (uint64 i = 0; i < page_count; i++) {
        tlb_flush_pcid_page(space->pcid, start_va + i * PAGE_4K_SIZE);
    }
}

static inline void vmm_tlb_flush_space(vm_space_t *space) {
    if (space->pcid == 0) return;
    tlb_flush_pcid_all(space->pcid);
}

static void vmm_tlb_batch_commit(vm_space_t *space, vm_tlb_batch_t *batch) {
    if (batch->count == 0 && !batch->flush_all) return;

    if (batch->flush_all) {
        if (batch->is_global) {
            tlb_flush_all();
        } else {
            vmm_tlb_flush_space(space);
        }
        goto clear_batch;
    }

    if (space->pcid == 0 && !batch->is_global) {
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
            if (batch->is_global || pcid == 0) {
                tlb_flush_page(va);
            } else {
                tlb_flush_pcid_page(pcid, va);
            }
        }
    }

clear_batch:
    tlb_batch_init(batch);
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

/* 页表漫游状态机：直接记录物理地址，免除 page_t 转换 */
typedef struct {
    uint64 *entry;
    uint64 *parent_ptes[5];
    uint64  page_pas[5];
    uint8   count;
} vm_walk_state_t;

typedef struct {
    vm_space_t     *space;
    vm_tlb_batch_t *tlb_batch;
    uint64          flags;
} vm_op_ctx_t;

/* ========================================================================== */
/*                          页表通用遍历 (Walk)                               */
/* ========================================================================== */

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

            table_va[idx] = new_table_pa | us_flag | HW_PAGE_P | HW_PAGE_RW;
            cur_table_pa  = new_table_pa;
        }
    }

    uint64 *final_table_va = (uint64 *)pa_to_va(cur_table_pa);
    state->entry = &final_table_va[vmm_get_index(vaddr, target_level)];
    return VM_SUCCESS;
}

/* ========================================================================== */
/*                          大页拆分引擎 (Huge Page Splitter)                 */
/* ========================================================================== */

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

    uint64 dir_user_flag = *entry & HW_PAGE_US;
    *entry = sub_table_pa | HW_PAGE_P | HW_PAGE_RW | dir_user_flag;

    /* 区分全局页与非全局用户页刷新旧大页 TLB */
    if (is_global || space->pcid == 0) {
        tlb_flush_page(vaddr);
    } else {
        tlb_flush_pcid_page(space->pcid, vaddr);
    }
    return VM_SUCCESS;
}

/* ========================================================================== */
/*                          高内聚区间映射与事务回滚引擎                      */
/* ========================================================================== */

vm_status_e vm_map_range(vm_space_t *space, uint64 vaddr, uint64 paddr, uint64 size, uint64 flags) {
    if (!size || (vaddr & PAGE_4K_OFFSET_MASK) || (paddr & PAGE_4K_OFFSET_MASK) ||
        (size & PAGE_4K_OFFSET_MASK)) {
        return VM_ERR_INVALID_ARGS;
    }
    if (!vmm_is_canonical(vaddr, space->paging_level) ||
        !vmm_is_canonical(vaddr + size - 1, space->paging_level)) {
        return VM_ERR_CANONICAL;
    }

    vm_tlb_batch_t tlb_batch;
    tlb_batch_init(&tlb_batch);

    uint64 curr_va = vaddr, curr_pa = paddr, mapped_bytes = 0;
    vm_status_e status;
    uint8 max_allowed_level = (uint8)GET_MAX_LEVEL(flags);

    while (mapped_bytes < size) {
        uint64 remaining    = size - mapped_bytes;
        uint8  target_level = PAGE_LVL_4K;
        uint64 step_bytes   = PAGE_4K_SIZE;
        uint64 new_flags    = flags;

        if (max_allowed_level >= PAGE_LVL_1G && remaining >= PAGE_1G_SIZE &&
            !(curr_va & PAGE_1G_OFFSET_MASK) && !(curr_pa & PAGE_1G_OFFSET_MASK)) {
            target_level = PAGE_LVL_1G;
            step_bytes   = PAGE_1G_SIZE;
            new_flags   |= HW_PAGE_PS;
        } else if (max_allowed_level >= PAGE_LVL_2M && remaining >= PAGE_2M_SIZE &&
                   !(curr_va & PAGE_2M_OFFSET_MASK) && !(curr_pa & PAGE_2M_OFFSET_MASK)) {
            target_level = PAGE_LVL_2M;
            step_bytes   = PAGE_2M_SIZE;
            new_flags   |= HW_PAGE_PS;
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

            if (target_level > PAGE_LVL_4K && !(*entry & HW_PAGE_PS)) {
                for (uint8 i = 0; i < state.count; i++) {
                    *(state.parent_ptes[i]) = 0;
                    pmm_free(state.page_pas[i], 0);
                }
                vm_unmap_range(space, curr_va, step_bytes, UNMAP_FLAG_NONE);
                continue;
            }

            uint64 old_pa = *entry & PAGE_FRAME_MASK;
            if ((new_flags & SW_FLAG_FREE_OLD_PHYS) && old_pa != 0ULL) {
                pmm_free(old_pa, vmm_level_to_order(target_level));
            }

            tlb_batch_add(&tlb_batch, curr_va, step_bytes, step_bytes,
                          (new_flags & HW_PAGE_G) ? TRUE : FALSE);
        }

        uint64 pte_flags = new_flags & PTE_WRITE_MASK;
        *entry = (curr_pa & PAGE_FRAME_MASK) | pte_flags;

        curr_va      += step_bytes;
        curr_pa      += step_bytes;
        mapped_bytes += step_bytes;
    }

    vmm_tlb_batch_commit(space, &tlb_batch);
    return VM_SUCCESS;

rollback:
    if (mapped_bytes > 0) vm_unmap_range(space, vaddr, mapped_bytes, UNMAP_FLAG_NONE);
    return status;
}

/* ========================================================================== */
/*                          范围解映射与自动修剪                              */
/* ========================================================================== */

static boolean vmm_unmap_tree_range(vm_op_ctx_t *ctx, uint64 table_pa, uint8 lvl,
                                    uint64 start, uint64 end) {
    vm_space_t     *space = ctx->space;
    uint32          flags = (uint32)ctx->flags;
    vm_tlb_batch_t *batch = ctx->tlb_batch;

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

            if (lvl == PAGE_LVL_4K || ((entry & HW_PAGE_PS) && cur == entry_base && sub_end == next_boundary)) {
                table_va[idx] = 0;

                if ((flags & UNMAP_FLAG_FREE_PHYS) && old_pa != 0ULL) {
                    pmm_free(old_pa, vmm_level_to_order(lvl));
                }
                tlb_batch_add(batch, cur, step, step, is_global);

            } else if (entry & HW_PAGE_PS) {
                if (vm_split_huge_page(space, entry_base, (vm_page_lvl_e)lvl) == VM_SUCCESS) {
                    entry = table_va[idx];
                    uint64 next_pa = entry & PAGE_FRAME_MASK;
                    if (vmm_unmap_tree_range(ctx, next_pa, lvl - 1, cur, sub_end)) {
                        table_va[idx] = 0;
                    }
                }
            } else {
                uint64 next_pa = entry & PAGE_FRAME_MASK;
                if (vmm_unmap_tree_range(ctx, next_pa, lvl - 1, cur, sub_end)) {
                    table_va[idx] = 0;
                }
            }
        }
        cur = sub_end;
    }

    /* 后序遍历自底向上修剪全空中间页表 */
    if (lvl != space->paging_level) {
        for (uint64 i = 0; i < 512; i++) {
            if (table_va[i] & HW_PAGE_P) return FALSE;
        }
        pmm_free(table_pa, 0);
        return TRUE;
    }
    return FALSE;
}

vm_status_e vm_unmap_range(vm_space_t *space, uint64 vaddr, uint64 size, uint32 flags) {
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
        .space     = space,
        .tlb_batch = &tlb_batch,
        .flags     = flags
    };

    vmm_unmap_tree_range(&ctx, space->cr3_root, space->paging_level, vaddr, vaddr + size);
    vmm_tlb_batch_commit(space, &tlb_batch);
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
        .space     = space,
        .tlb_batch = &tlb_batch,
        .flags     = new_flags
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