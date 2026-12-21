/**
 * @file vmalloc.c
 * @brief MOS_UEFI 离散虚拟内存与外设重映射子系统（增强红黑树 + 哨兵双向链表 + 同余大页对齐）
 *
 * 核心保障：
 *   1. 全局哨兵链表 vmap_area_list：所有 VMA 按虚拟地址升序串入统一双向链表，
 *      使用标准 list_add / list_add_tail 编织，彻底消除首次切割断链与漏合并隐患；
 *   2. 事务安全切割：三段切割前先预分配全部所需 VMA 描述符，OOM 时零破坏安全返回 NULL；
 *   3. 完整页内偏移支持：_ioremap() 与 memremap() 均向下对齐 4 KB 并保留页内偏移，
 *      且所有映射 API 严格校验 vm_map_range() 返回值并执行失败回滚。
 */

#include "../include/vmalloc.h"
#include "../include/buddy.h"
#include "../include/slub.h"
#include "../include/printk.h"

extern vm_space_t kernel_space;

/* ========================================================================== */
/*                         VMA 虚拟内存区域属性标志位                         */
/* ========================================================================== */

#define VM_ALLOC            0x00000002ULL /* 由 vmalloc() / vmalloc_reserve_vaddr() 分配 */
#define VM_MODULES          0x00000004ULL /* 由 module_remap() 分配的内核模块执行区 */
#define VM_IOREMAP          0x00000008ULL /* 由 ioremap() / memremap() 映射的设备或保留区 */

/* ========================================================================== */
/*                   核心管理器：忙碌/空闲红黑树 + 全局地址序链表              */
/* ========================================================================== */

rb_root_t   used_vmap_area_root = { NULL }; /* 已分配忙碌虚拟区间红黑树（按 va_start 查找释放） */
rb_root_t   free_vmap_area_root = { NULL }; /* 可用空闲虚拟区间增强红黑树（按 subtree_max_size 剪枝） */
list_head_t vmap_area_list;                 /* 全局哨兵链表头：所有空闲/忙碌 VMA 按虚拟地址严格升序排列 */

/* ========================================================================== */
/*                        增强红黑树回调 (Augmented RB-Tree)                   */
/* ========================================================================== */

/**
 * @brief 重新计算并维护当前节点及其子树中的最大空闲块容量 (subtree_max_size)
 *
 * @param vmap_area 目标 VMA 节点
 * @param exit      为 TRUE 且最大值未变化时短路退出，提前终止向上冒泡
 * @return boolean  返回 TRUE 表示触发短路退出，无需继续向上传播
 */
static boolean compute_max(vmap_area_t *vmap_area, boolean exit) {
    vmap_area_t *child;
    rb_node_t   *node = &vmap_area->rb_node;
    uint64       max  = vmap_area->va_end - vmap_area->va_start;

    if (node->left) {
        child = CONTAINER_OF(node->left, vmap_area_t, rb_node);
        if (child->subtree_max_size > max) max = child->subtree_max_size;
    }
    if (node->right) {
        child = CONTAINER_OF(node->right, vmap_area_t, rb_node);
        if (child->subtree_max_size > max) max = child->subtree_max_size;
    }

    if (exit && vmap_area->subtree_max_size == max) return TRUE;

    vmap_area->subtree_max_size = max;
    return FALSE;
}

/**
 * @brief 【回调】红黑树旋转后修复增强数据
 */
static void vmap_area_augment_rotate(rb_node_t *old_node, rb_node_t *new_node) {
    vmap_area_t *old_vmap = CONTAINER_OF(old_node, vmap_area_t, rb_node);
    vmap_area_t *new_vmap = CONTAINER_OF(new_node, vmap_area_t, rb_node);
    new_vmap->subtree_max_size = old_vmap->subtree_max_size;
    compute_max(old_vmap, FALSE);
}

/**
 * @brief 【回调】节点被后继者替换时复制增强数据
 */
static void vmap_area_augment_copy(rb_node_t *old_node, rb_node_t *new_node) {
    vmap_area_t *old_vmap = CONTAINER_OF(old_node, vmap_area_t, rb_node);
    vmap_area_t *new_vmap = CONTAINER_OF(new_node, vmap_area_t, rb_node);
    new_vmap->subtree_max_size = old_vmap->subtree_max_size;
}

/**
 * @brief 【回调】节点插入、删除或区间变更后自底向上冒泡更新 subtree_max_size
 */
static void vmap_area_augment_propagate(rb_node_t *start_node, rb_node_t *stop_node) {
    while (start_node != stop_node) {
        vmap_area_t *vmap_area = CONTAINER_OF(start_node, vmap_area_t, rb_node);
        if (compute_max(vmap_area, TRUE)) break;
        start_node = rb_parent(start_node);
    }
}

rb_augment_callbacks_f vmap_area_augment_callbacks = {
    .rotate    = vmap_area_augment_rotate,
    .copy      = vmap_area_augment_copy,
    .propagate = vmap_area_augment_propagate
};

/* ========================================================================== */
/*                           树节点调度基础操作                               */
/* ========================================================================== */

/**
 * @brief 将一个 VMA 区块按虚拟基址 va_start 插入指定红黑树
 */
void insert_vmap_area(rb_root_t *root, vmap_area_t *vmap_area, rb_augment_callbacks_f *augment) {
    rb_node_t **link   = &root->rb_node;
    rb_node_t  *parent = NULL;

    while (*link) {
        parent = *link;
        vmap_area_t *curr = CONTAINER_OF(parent, vmap_area_t, rb_node);
        if (vmap_area->va_start < curr->va_start) {
            link = &parent->left;
        } else if (vmap_area->va_start > curr->va_start) {
            link = &parent->right;
        } else {
            PR_ERROR("FATAL: VMA overlap detected at %#lx!\n", vmap_area->va_start);
            return;
        }
    }
    rb_insert(root, &vmap_area->rb_node, parent, link, augment);
}

/**
 * @brief 将一个 VMA 区块从指定红黑树中剥离
 */
static inline void erase_vmap_area(rb_root_t *root, vmap_area_t *vmap_area,
                                   rb_augment_callbacks_f *augment) {
    rb_erase(root, &vmap_area->rb_node, augment);
}

/**
 * @brief 分配并初始化一个 VMA 描述符（带 OOM 判空保护）
 *
 * @return vmap_area_t* 成功返回描述符指针，SLUB OOM 返回 NULL
 */
vmap_area_t *create_vmap_area(uint64 va_start, uint64 va_end, uint64 flags) {
    vmap_area_t *vmap = (vmap_area_t *)kmalloc(sizeof(vmap_area_t));
    if (vmap == NULL) {
        return NULL;
    }

    vmap->va_start         = va_start;
    vmap->va_end           = va_end;
    vmap->flags            = flags;
    vmap->subtree_max_size = 0ULL;
    list_head_init(&vmap->list);

    return vmap;
}

static inline uint64 get_subtree_max_size(rb_node_t *node) {
    if (!node) return 0ULL;
    return (CONTAINER_OF(node, vmap_area_t, rb_node))->subtree_max_size;
}

/* ========================================================================== */
/*                           核心搜索与事务切分引擎                            */
/* ========================================================================== */

/**
 * @brief 同余对齐算法：求满足 (VA % align) == align_offset 且 VA >= addr 的最小虚拟地址
 *
 * 用于硬件大页同余着色（保证 VA 与 PA 处于相同的 2M / 1G 页内偏移，触发 VMM 自动升阶）。
 */
static inline uint64 get_align_offset_va(uint64 addr, uint64 align, uint64 align_offset) {
    align_offset &= (align - 1ULL);
    uint64 current_offset = addr & (align - 1ULL);

    if (current_offset <= align_offset) {
        return addr - current_offset + align_offset;
    } else {
        return addr - current_offset + align + align_offset;
    }
}

/**
 * @brief 最低地址最佳适应搜索（利用增强红黑树 subtree_max_size 实现 O(log N) 剪枝）
 */
static inline vmap_area_t *find_vmap_lowest_match(uint64 min_addr, uint64 max_addr,
                                                  uint64 size, uint64 align, uint64 align_offset) {
    rb_node_t   *node           = free_vmap_area_root.rb_node;
    vmap_area_t *best_vmap_area = NULL;
    uint64       best_va_start  = 0xFFFFFFFFFFFFFFFFULL;

    while (node) {
        vmap_area_t *vmap_area = CONTAINER_OF(node, vmap_area_t, rb_node);

        uint64 search_start = (vmap_area->va_start > min_addr) ? vmap_area->va_start : min_addr;
        uint64 candidate_va = get_align_offset_va(search_start, align, align_offset);
        uint64 align_va_end = candidate_va + size;

        /* 1. 合法性检查（含无符号溢出防护）并更新最低地址候选 */
        if (align_va_end >= candidate_va &&
            candidate_va >= min_addr &&
            align_va_end <= max_addr &&
            align_va_end <= vmap_area->va_end) {
            if (best_va_start > candidate_va) {
                best_va_start  = candidate_va;
                best_vmap_area = vmap_area;
            }
        }

        /* 2. 只有当左子树容量足够且可能落在 min_addr 之后时才下探左子树 */
        if (vmap_area->va_start > min_addr && get_subtree_max_size(node->left) >= size) {
            node = node->left;
        } else {
            /* 左边无更低地址解；若当前已有合法候选则即为全局最低地址，直接终止 */
            if (best_va_start != 0xFFFFFFFFFFFFFFFFULL) {
                break;
            }
            node = node->right;
        }
    }
    return best_vmap_area;
}

/**
 * @brief 从选定的空闲块 vmap_area 中精准切割出 [align_va_start, align_va_end)
 *
 * 工程保障：
 *   1. 先完成全部 kmalloc 分配，确认无 OOM 后再修改原节点与红黑树，杜绝半修改破坏；
 *   2. 统一使用标准双向链表原语 list_add / list_add_tail 接入全局哨兵链表 vmap_area_list，
 *      严格维持所有 VMA 按虚拟地址升序链接。
 *
 * @return vmap_area_t* 成功返回切割出的目标 VMA（已从空闲树脱离），OOM 返回 NULL
 */
static vmap_area_t *split_vmap_area(vmap_area_t *vmap_area, uint64 min_addr,
                                    uint64 size, uint64 align, uint64 align_offset) {
    uint64 search_start   = (vmap_area->va_start > min_addr) ? vmap_area->va_start : min_addr;
    uint64 align_va_start = get_align_offset_va(search_start, align, align_offset);
    uint64 align_va_end   = align_va_start + size;

    /* 情况 1：完全贴合整块，直接从空闲树摘除复用，链表位置保持不变 */
    if (align_va_start == vmap_area->va_start && align_va_end == vmap_area->va_end) {
        erase_vmap_area(&free_vmap_area_root, vmap_area, &vmap_area_augment_callbacks);
        return vmap_area;
    }

    /* 情况 2：头部切分（[new_vmap] | [vmap_area 剩余右侧]） */
    if (align_va_start == vmap_area->va_start) {
        vmap_area_t *new_vmap = create_vmap_area(align_va_start, align_va_end, 0ULL);
        if (new_vmap == NULL) return NULL;

        vmap_area->va_start = align_va_end;
        vmap_area_augment_propagate(&vmap_area->rb_node, NULL);

        /* 将 new_vmap 插入 vmap_area 之前（list_add_tail 语义：插在目标节点前驱位置） */
        list_add_tail(&new_vmap->list, &vmap_area->list);
        return new_vmap;
    }

    /* 情况 3：尾部切分（[vmap_area 剩余左侧] | [new_vmap]） */
    if (align_va_end == vmap_area->va_end) {
        vmap_area_t *new_vmap = create_vmap_area(align_va_start, align_va_end, 0ULL);
        if (new_vmap == NULL) return NULL;

        vmap_area->va_end = align_va_start;
        vmap_area_augment_propagate(&vmap_area->rb_node, NULL);

        /* 将 new_vmap 插入 vmap_area 之后 */
        list_add(&new_vmap->list, &vmap_area->list);
        return new_vmap;
    }

    /* 情况 4：中部三段切分（[vmap_area 左侧] | [new_vmap 目标] | [right_free 右侧]） */
    vmap_area_t *new_vmap   = create_vmap_area(align_va_start, align_va_end, 0ULL);
    vmap_area_t *right_free = create_vmap_area(align_va_end, vmap_area->va_end, 0ULL);
    if (new_vmap == NULL || right_free == NULL) {
        /* 任一分配失败即完整回滚，保证空闲树与链表 100% 未受污染 */
        if (new_vmap != NULL)   kfree(new_vmap);
        if (right_free != NULL) kfree(right_free);
        return NULL;
    }

    /* 先收缩左侧原块并冒泡更新最大容量，再将右侧剩余空闲块挂入空闲树 */
    vmap_area->va_end = align_va_start;
    vmap_area_augment_propagate(&vmap_area->rb_node, NULL);
    insert_vmap_area(&free_vmap_area_root, right_free, &vmap_area_augment_callbacks);

    /* 按升序依次编织：vmap_area <-> new_vmap <-> right_free */
    list_add(&new_vmap->list, &vmap_area->list);
    list_add(&right_free->list, &new_vmap->list);
    return new_vmap;
}

/**
 * @brief 分配一段带尾部 4 KB 警戒隔离页（Guard Hole）的虚拟区间并挂入忙碌树
 */
static vmap_area_t *alloc_vmap_area(uint64 va_start, uint64 va_end, uint64 size,
                                    uint64 align, uint64 align_offset, uint64 flags) {
    /* 每次分配强制追加 4 KB 未映射警戒页，捕获驱动越界写 */
    uint64 real_size = size + PAGE_4K_SIZE;
    if (real_size < size) return NULL;

    vmap_area_t *vmap = find_vmap_lowest_match(va_start, va_end, real_size, align, align_offset);
    if (vmap == NULL) return NULL;

    vmap = split_vmap_area(vmap, va_start, real_size, align, align_offset);
    if (vmap == NULL) return NULL;

    vmap->flags = flags;
    insert_vmap_area(&used_vmap_area_root, vmap, NULL);
    return vmap;
}

/* ========================================================================== */
/*                           回收与相邻碎片合并引擎                            */
/* ========================================================================== */

/**
 * @brief 沿着全局哨兵链表  尝试与左右相邻空闲块融合，消vmap_area_list除外部碎片
 */
static inline void merge_free_vmap_area(vmap_area_t *vmap) {
    /* 1. 尝试向左合并（跳过哨兵头 vmap_area_list） */
    if (vmap->list.prev != &vmap_area_list) {
        vmap_area_t *prev_vmap = CONTAINER_OF(vmap->list.prev, vmap_area_t, list);
        if (prev_vmap->flags == 0ULL && prev_vmap->va_end == vmap->va_start) {
            vmap->va_start = prev_vmap->va_start;
            list_del(&prev_vmap->list);
            erase_vmap_area(&free_vmap_area_root, prev_vmap, &vmap_area_augment_callbacks);
            kfree(prev_vmap);
        }
    }

    /* 2. 尝试向右合并（跳过哨兵头 vmap_area_list） */
    if (vmap->list.next != &vmap_area_list) {
        vmap_area_t *next_vmap = CONTAINER_OF(vmap->list.next, vmap_area_t, list);
        if (next_vmap->flags == 0ULL && vmap->va_end == next_vmap->va_start) {
            vmap->va_end = next_vmap->va_end;
            list_del(&next_vmap->list);
            erase_vmap_area(&free_vmap_area_root, next_vmap, &vmap_area_augment_callbacks);
            kfree(next_vmap);
        }
    }
}

/**
 * @brief 将已释放的忙碌 VMA 从忙碌树摘除、合并相邻空闲块并归还空闲树
 */
static void free_vmap_area(vmap_area_t *vmap) {
    erase_vmap_area(&used_vmap_area_root, vmap, NULL);
    merge_free_vmap_area(vmap);
    vmap->flags = 0ULL;
    insert_vmap_area(&free_vmap_area_root, vmap, &vmap_area_augment_callbacks);
}

/**
 * @brief 通过虚拟起始地址在忙碌树中反查 VMA 描述符
 */
vmap_area_t *find_vmap_area(uint64 va_start) {
    rb_node_t *node = used_vmap_area_root.rb_node;
    while (node) {
        vmap_area_t *vmap = CONTAINER_OF(node, vmap_area_t, rb_node);
        if (vmap->va_start == va_start) return vmap;
        node = (va_start > vmap->va_start) ? node->right : node->left;
    }
    return NULL;
}

/* ========================================================================== */
/*                    顶层 API 层：vmalloc / ioremap / memremap                */
/* ========================================================================== */

/**
 * @brief 仅在 vmalloc 区域预留一段虚拟地址区间（不建立物理映射，供自定义映射子系统使用）
 */
uint64 vmalloc_reserve_vaddr(uint64 size) {
    if (size == 0ULL) return 0ULL;
    size = PAGE_4K_ALIGN(size);

    vmap_area_t *vmap = alloc_vmap_area(vm_layout.vmalloc_start, vm_layout.vmalloc_end,
                                        size, PAGE_4K_SIZE, 0ULL, VM_ALLOC);
    if (vmap == NULL) return 0ULL;
    return vmap->va_start;
}

/**
 * @brief 释放由 vmalloc_reserve_vaddr() 预留的纯虚拟地址区间
 */
void vmalloc_release_vaddr(uint64 va, uint64 size) {
    (void)size;
    if (va == 0ULL) return;

    vmap_area_t *vmap = find_vmap_area(va);
    if (vmap == NULL) {
        PR_WARN("vmalloc_release_vaddr: unknown vaddr %#lx\n", va);
        return;
    }
    free_vmap_area(vmap);
}

/**
 * @brief 在指定 NUMA 节点上分配虚拟连续、物理离散的内核动态内存
 *
 * 设计要点：
 *   1. 虚拟地址管理：在 vmalloc 虚拟区分配带尾部 4 KB 未映射 Guard Hole 的 VMA，
 *      用于捕获驱动或子系统的尾部越界访存；
 *   2. NUMA 软亲和策略：逐页调用 buddy_alloc_pages_node(0U, nid)：
 *      - nid == NUMA_NO_NODE 或命中当前 CPU 本地节点时，自动走无锁 PCP 快路径；
 *      - 指定远端节点时，直达目标 Zone 分配；若目标节点枯竭或离线，
 *        由 Buddy 按预计算的 SLIT 距离路由表自动降级到最近在线节点；
 *   3. 事务性全量回滚：任意一页物理分配 OOM 或页表映射失败，立即释放已分配页、
 *      解除已建立映射（同步刷 TLB）并归还 VMA，保证零内存泄漏、零悬空页表项。
 *
 * @param size 申请字节数（> 0，自动向上 4 KB 对齐）
 * @param nid  目标逻辑 NUMA 节点 ID（传 NUMA_NO_NODE 走本地节点）
 * @return void* 成功返回虚拟基址，失败返回 NULL
 */
void *vmalloc_node(uint64 size, uint32 nid) {
    /* 1. 尺寸合法性与向上对齐溢出防护（避免极大 size 对齐后回绕为 0） */
    if (size == 0ULL) {
        return NULL;
    }
    uint64 aligned_size = PAGE_4K_ALIGN(size);
    if (aligned_size == 0ULL) {
        return NULL;
    }

    /* 2. 目标 NUMA 节点范围校验：仅允许 NUMA_NO_NODE 或有效逻辑节点槽位 */
    if (nid != NUMA_NO_NODE && nid >= numa_info.nr_possible_nodes) {
        PR_WARN("[VMALLOC] Invalid target NUMA node %d (nr_possible=%d)\n",
                nid, numa_info.nr_possible_nodes);
        return NULL;
    }

    /* 3. 在 vmalloc 虚拟区预留连续虚址（内部自动追加 4 KB Guard Hole 并挂入忙碌红黑树） */
    vmap_area_t *vmap = alloc_vmap_area(vm_layout.vmalloc_start, vm_layout.vmalloc_end,
                                        aligned_size, PAGE_4K_SIZE, 0ULL, VM_ALLOC);
    if (vmap == NULL) {
        return NULL;
    }

    /* 4. 按 4 KB 粒度逐页向目标 NUMA 节点申请物理页并建立内核读写不可执行（RW + NX）映射 */
    uint64 va         = vmap->va_start;
    uint64 page_count = aligned_size >> PAGE_4K_SHIFT;

    while (page_count--) {
        /* 强制按 order=0 分配独立物理页，保证后续 vfree() 逐页回收与 Buddy 阶数严格一致 */
        page_t *page = buddy_alloc_pages_node(0U, nid);
        if (page == NULL) {
            goto rollback;
        }

        if (vm_map_range(&kernel_space, va, page_to_pa(page), PAGE_4K_SIZE,
                         PAGE_KERNEL_DATA_RW) != VM_SUCCESS) {
            /* 当前页尚未写入页表，须手动归还；此前已映射页交给 rollback 统一解映射并释放 */
            buddy_free_pages(page);
            goto rollback;
        }

        va += PAGE_4K_SIZE;
    }

    return (void *)vmap->va_start;

rollback:
    /* 5. 失败事务回滚：仅清理已完成映射的 [va_start, va) 区间并归还其底层物理页 */
    if (va > vmap->va_start) {
        vm_unmap_range(&kernel_space, vmap->va_start, va - vmap->va_start, UNMAP_FLAG_FREE_PHYS);
    }
    free_vmap_area(vmap);
    return NULL;
}


/**
 * @brief 释放由 vmalloc() 申请的虚拟内存及其底层物理页帧
 */
void vfree(void *ptr) {
    if (ptr == NULL) return;
    vmap_area_t *vmap = find_vmap_area((uint64)ptr);
    if (vmap == NULL) return;

    /* 排除尾部的 4 KB 未映射 Guard Hole */
    uint64 mapped_size = (vmap->va_end - vmap->va_start) - PAGE_4K_SIZE;
    vm_unmap_range(&kernel_space, vmap->va_start, mapped_size, UNMAP_FLAG_FREE_PHYS);
    free_vmap_area(vmap);
}

/**
 * @brief 根据目标物理区间长度与对齐情况探测最佳大页映射粒度（1G / 2M / 4K）
 */
static inline uint64 get_optimal_vmap_align(uint64 pa, uint64 size) {
    uint64 pa_end = pa + size;

    if (pa_end > PAGE_1G_ALIGN(pa) && (pa_end - PAGE_1G_ALIGN(pa)) >= PAGE_1G_SIZE) {
        return PAGE_1G_SIZE;
    }
    if (pa_end > PAGE_2M_ALIGN(pa) && (pa_end - PAGE_2M_ALIGN(pa)) >= PAGE_2M_SIZE) {
        return PAGE_2M_SIZE;
    }
    return PAGE_4K_SIZE;
}

/**
 * @brief 外设寄存器映射引擎底层核心（支持页内非对齐偏移与 2M/1G 大页同余着色）
 */
void *_io_remap(uint64 start_pa, uint64 size, uint64 flags) {
    if (size == 0ULL) return NULL;

    uint64 offset       = start_pa & PAGE_4K_OFFSET_MASK;
    uint64 aligned_pa   = PAGE_4K_ALIGN_DOWN(start_pa);
    uint64 aligned_size = PAGE_4K_ALIGN(size + offset);

    uint64 optimal_align = get_optimal_vmap_align(aligned_pa, aligned_size);
    uint64 align_offset  = aligned_pa & (optimal_align - 1ULL);

    vmap_area_t *vmap = alloc_vmap_area(vm_layout.io_map_start, vm_layout.io_map_end,
                                        aligned_size, optimal_align, align_offset, VM_IOREMAP);
    if (vmap == NULL) return NULL;

    vm_status_e err = vm_map_range(&kernel_space, vmap->va_start, aligned_pa,
                                   aligned_size, flags | SW_FLAG_MAX_1G);
    if (err != VM_SUCCESS) {
        free_vmap_area(vmap);
        return NULL;
    }

    return (void *)(vmap->va_start + offset);
}

/**
 * @brief 映射外设寄存器（Weak Uncacheable）
 */
void *io_remap(uint64 start_pa, uint64 size) {
    return _io_remap(start_pa, size, PAGE_KERNEL_MMIO_WUC);
}

/**
 * @brief 映射外设显存等大吞吐区域（Write-Combining）
 */
void *io_remap_wc(uint64 start_pa, uint64 size) {
    return _io_remap(start_pa, size, PAGE_KERNEL_MMIO_WC);
}

/**
 * @brief 解除外设或系统保留 RAM 的虚拟映射（不释放底层物理帧）
 */
int32 io_reunmap(void *ptr) {
    if (ptr == NULL) return -1;

    uint64 aligned_va = (uint64)ptr & PAGE_4K_MASK;
    vmap_area_t *vmap = find_vmap_area(aligned_va);
    if (vmap == NULL) return -1;

    uint64 mapped_size = (vmap->va_end - vmap->va_start) - PAGE_4K_SIZE;
    vm_unmap_range(&kernel_space, aligned_va, mapped_size, UNMAP_FLAG_NONE);
    free_vmap_area(vmap);
    return 0;
}

/**
 * @brief 将连续的系统保留 RAM（如 ACPI 表、固件数据区）以 Write-Back 方式映射到内核虚址
 *
 * 自动处理非 4 KB 对齐的起始物理地址并在返回指针中补回页内偏移，映射失败自动回滚。
 */
void *mem_remap(uint64 start_pa, uint64 size) {
    if (size == 0ULL) return NULL;

    uint64 offset       = start_pa & PAGE_4K_OFFSET_MASK;
    uint64 aligned_pa   = PAGE_4K_ALIGN_DOWN(start_pa);
    uint64 aligned_size = PAGE_4K_ALIGN(size + offset);

    vmap_area_t *vmap = alloc_vmap_area(vm_layout.vmalloc_start, vm_layout.vmalloc_end,
                                        aligned_size, PAGE_4K_SIZE, 0ULL, VM_IOREMAP);
    if (vmap == NULL) return NULL;

    if (vm_map_range(&kernel_space, vmap->va_start, aligned_pa,
                     aligned_size, PAGE_KERNEL_DATA_RW) != VM_SUCCESS) {
        free_vmap_area(vmap);
        return NULL;
    }

    return (void *)(vmap->va_start + offset);
}

/**
 * @brief 释放 memremap() 创建的虚拟映射（不释放固件/保留物理内存）
 */
int32 unmemA_remap(void *ptr) {
    return io_reunmap(ptr);
}

/**
 * @brief 为内核动态模块 (KO) 映射最高 1.5 GB 专属虚拟空间（带判空与映射失败回滚）
 */
void *module_remap(uint64 start_pa, uint64 size) {
    if (size == 0ULL || (start_pa & PAGE_4K_OFFSET_MASK) != 0ULL) return NULL;
    uint64 aligned_size = PAGE_4K_ALIGN(size);

    vmap_area_t *vmap = alloc_vmap_area(vm_layout.module_start, vm_layout.module_end,
                                        aligned_size, PAGE_4K_SIZE, 0ULL, VM_MODULES);
    if (vmap == NULL) return NULL;

    if (vm_map_range(&kernel_space, vmap->va_start, start_pa,
                     aligned_size, PAGE_KERNEL_DATA_RW) != VM_SUCCESS) {
        free_vmap_area(vmap);
        return NULL;
    }

    return (void *)vmap->va_start;
}

/**
 * @brief 解除模块映射并回收模块代码/数据所占用的物理页帧
 */
int32 unmodule_remap(void *ptr) {
    if (ptr == NULL) return -1;
    vmap_area_t *vmap = find_vmap_area((uint64)ptr);
    if (vmap == NULL) return -1;

    uint64 mapped_size = (vmap->va_end - vmap->va_start) - PAGE_4K_SIZE;
    vm_unmap_range(&kernel_space, vmap->va_start, mapped_size, UNMAP_FLAG_FREE_PHYS);
    free_vmap_area(vmap);
    return 0;
}

/**
 * @brief 动态修饰已映射区间的硬件权限属性（如将模块代码页改为只读可执行 RX）
 */
int32 _set_memory_flags(uint64 vaddr, uint64 size, uint64 flags) {
    if (vaddr == 0ULL || size == 0ULL) return -1;

    uint64 aligned_vaddr = vaddr & PAGE_4K_MASK;
    uint64 aligned_size  = PAGE_4K_ALIGN(size + (vaddr - aligned_vaddr));

    return (vm_protect_range(&kernel_space, aligned_vaddr, aligned_size, flags) == VM_SUCCESS)
               ? 0
               : -1;
}