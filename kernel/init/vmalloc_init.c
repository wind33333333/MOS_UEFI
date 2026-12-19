/**
 * @file vmalloc_init.c
 * @brief MOS_UEFI vmalloc 子系统引导初始化
 */

#include "vmalloc.h"
#include "vmm.h"
#include "printk.h"
#include "rbtree.h"

/* 引用 vmalloc.c 中定义的全局树根、哨兵链表头与增强回调 */
extern rb_root_t              used_vmap_area_root;
extern rb_root_t              free_vmap_area_root;
extern list_head_t            vmap_area_list;
extern rb_augment_callbacks_f vmap_area_augment_callbacks;

extern vmap_area_t *create_vmap_area(uint64 va_start, uint64 va_end, uint64 flags);
extern void         insert_vmap_area(rb_root_t *root, vmap_area_t *vmap_area,
                                     rb_augment_callbacks_f *augment);

/**
 * @brief 注册一个顶级初始空闲虚拟区间到全局哨兵链表与空闲增强红黑树
 *
 * 注意：调用方必须按虚拟地址严格从低到高顺序依次调用，确保 vmap_area_list 初始即有序。
 */
static void vmalloc_register_initial_region(const char *name, uint64 va_start, uint64 va_end) {
    vmap_area_t *vmap = create_vmap_area(va_start, va_end, 0ULL);
    if (vmap == NULL) {
        PR_ERROR("PANIC: [VMALLOC] OOM creating initial region '%s' [%#lx, %#lx)\n",
                 name, va_start, va_end);
        while (1) asm_hlt();
    }

    /* 尾插挂入全局哨兵链表，彻底消除单节点自环导致的首次切割断链 Bug */
    list_add_tail(&vmap->list, &vmap_area_list);
    insert_vmap_area(&free_vmap_area_root, vmap, &vmap_area_augment_callbacks);
}

/**
 * @brief 初始化 vmalloc / ioremap / module 三大动态内核虚拟空间资源池
 *
 * 调用前置条件：vm_layout_init() 与 slub_init() 均已完成。
 */
void vmalloc_init(void) {
    /* 1. 初始化全局树根与地址序哨兵链表头 */
    used_vmap_area_root.rb_node = NULL;
    free_vmap_area_root.rb_node = NULL;
    list_head_init(&vmap_area_list);

    /*
     * 2. 严格按虚拟地址从低到高顺序注入三大顶级空闲区间（区间之间由 vm_layout 留出 Guard Hole）：
     *    vmalloc_start < io_map_start < module_start
     */
    vmalloc_register_initial_region("vmalloc", vm_layout.vmalloc_start, vm_layout.vmalloc_end);
    vmalloc_register_initial_region("io_map",  vm_layout.io_map_start,  vm_layout.io_map_end);
    vmalloc_register_initial_region("module",  vm_layout.module_start,  vm_layout.module_end);

    PR_OK("[VMALLOC] Memory System Ready (vmalloc / io_map / module).\n");
}