#pragma once

#include "moslib.h"

/**
 * @file vmm.h
 * @brief MOS_UEFI 统一虚拟内存页操作子系统头文件
 *
 * 核心架构特性：
 * 1. 泛化级数支持：原生兼容 x86_64 标准 4 级分页 (PML4) 与 5 级分页 (LA57 / PML5)。
 * 2. 多粒度大页：支持 4 KiB 标准页、2 MiB 大页及 1 GiB 巨页映射与动态就地拆分。
 * 3. PMM 门面解耦：底层页表帧分配/回收直接走 PMM 统一静态分支门面，启动期 memblock 与运行期 Buddy 透明切换。
 * 4. 事务性与回滚：范围映射支持故障现场全自动原子回滚，彻底杜绝页表残留与物理页泄漏。
 * 5. 树自修剪回收：解映射时后序遍历自底向上回收全空物理页表，杜绝页表空悬。
 */

/* ========================================================================== */
/*                           内存页基础尺寸与对齐宏                           */
/* ========================================================================== */

#define PAGE_4K_SHIFT            12
#define PAGE_4K_SIZE             (1ULL << PAGE_4K_SHIFT)
#define PAGE_4K_OFFSET_MASK      (PAGE_4K_SIZE - 1)
#define PAGE_4K_MASK             (~PAGE_4K_OFFSET_MASK)
#define PAGE_4K_ALIGN(addr)      (((uint64)(addr) + PAGE_4K_OFFSET_MASK) & PAGE_4K_MASK)
#define PAGE_4K_ALIGN_DOWN(addr) ((uint64)(addr) & PAGE_4K_MASK)

#define PAGE_2M_SHIFT            21
#define PAGE_2M_SIZE             (1ULL << PAGE_2M_SHIFT)
#define PAGE_2M_OFFSET_MASK      (PAGE_2M_SIZE - 1)
#define PAGE_2M_MASK             (~PAGE_2M_OFFSET_MASK)
#define PAGE_2M_ALIGN(addr)      (((uint64)(addr) + PAGE_2M_OFFSET_MASK) & PAGE_2M_MASK)
#define PAGE_2M_ALIGN_DOWN(addr) ((uint64)(addr) & PAGE_2M_MASK)

#define PAGE_1G_SHIFT            30
#define PAGE_1G_SIZE             (1ULL << PAGE_1G_SHIFT)
#define PAGE_1G_OFFSET_MASK      (PAGE_1G_SIZE - 1)
#define PAGE_1G_MASK             (~PAGE_1G_OFFSET_MASK)
#define PAGE_1G_ALIGN(addr)      (((uint64)(addr) + PAGE_1G_OFFSET_MASK) & PAGE_1G_MASK)
#define PAGE_1G_ALIGN_DOWN(addr) ((uint64)(addr) & PAGE_1G_MASK)

/* ========================================================================== */
/*                           硬件 PTE 属性标志位                              */
/* ========================================================================== */

#define HW_PAGE_P           (1ULL << 0)
#define HW_PAGE_RW          (1ULL << 1)
#define HW_PAGE_US          (1ULL << 2)
#define HW_PAGE_NX          (1ULL << 63)

#define HW_PAGE_PWT         (1ULL << 3)
#define HW_PAGE_PCD         (1ULL << 4)
#define HW_PAGE_4K_PAT      (1ULL << 7)
#define HW_PAGE_HUGE_PAT    (1ULL << 12)

#define HW_PAGE_A           (1ULL << 5)
#define HW_PAGE_D           (1ULL << 6)
#define HW_PAGE_PS          (1ULL << 7)
#define HW_PAGE_G           (1ULL << 8)

#define PAGE_FRAME_MASK     0x000FFFFFFFFFF000ULL

/* ========================================================================== */
/*                      缓存策略预设 (PAT Profile Presets)                    */
/* ========================================================================== */

#define CACHE_WB    (0)
#define CACHE_WC    (HW_PAGE_PWT)
#define CACHE_WUC   (HW_PAGE_PCD)
#define CACHE_UC    (HW_PAGE_PCD | HW_PAGE_PWT)

#define PAGE_KERNEL_CODE         (HW_PAGE_P | HW_PAGE_G | CACHE_WB)
#define PAGE_KERNEL_DATA_RO      (HW_PAGE_P | HW_PAGE_G | HW_PAGE_NX | CACHE_WB)
#define PAGE_KERNEL_DATA_RW      (HW_PAGE_P | HW_PAGE_G | HW_PAGE_NX | HW_PAGE_RW | CACHE_WB)
#define PAGE_KERNEL_MMIO_WUC     (HW_PAGE_P | HW_PAGE_G | HW_PAGE_NX | HW_PAGE_RW | CACHE_WUC)
#define PAGE_KERNEL_MMIO_WC      (HW_PAGE_P | HW_PAGE_G | HW_PAGE_NX | HW_PAGE_RW | CACHE_WC)
#define PAGE_KERNEL_MMIO_UC      (HW_PAGE_P | HW_PAGE_G | HW_PAGE_NX | HW_PAGE_RW | CACHE_UC)

#define PAGE_USER_CODE           (HW_PAGE_P | HW_PAGE_US | CACHE_WB)
#define PAGE_USER_DATA_RO        (HW_PAGE_P | HW_PAGE_US | CACHE_WB | HW_PAGE_NX)
#define PAGE_USER_DATA_RW        (HW_PAGE_P | HW_PAGE_US | CACHE_WB | HW_PAGE_NX | HW_PAGE_RW)

#define PTE_WRITE_MASK  (HW_PAGE_P | HW_PAGE_RW | HW_PAGE_US | HW_PAGE_PWT | \
                         HW_PAGE_PCD | HW_PAGE_A | HW_PAGE_D | HW_PAGE_PS | \
                         HW_PAGE_G | HW_PAGE_4K_PAT | HW_PAGE_HUGE_PAT | HW_PAGE_NX | \
                         0x0000000000000E00ULL)

/* ========================================================================== */
/*                         类型定义与状态枚举                                 */
/* ========================================================================== */

typedef enum {
    VM_SUCCESS            =  0,
    VM_SUCCESS_4K         =  1,
    VM_SUCCESS_2M         =  2,
    VM_SUCCESS_1G         =  3,
    VM_ERR_NOMEM          = -1,
    VM_ERR_ALREADY_MAPPED = -2,
    VM_ERR_NOT_MAPPED     = -3,
    VM_ERR_INVALID_ARGS   = -4,
    VM_ERR_CANONICAL      = -5,
    VM_ERR_SPLIT_FAILED   = -6,
    VM_ERR_UNSUPPORTED    = -7,
    VM_ERR_MISSING_PML5   = -8,
    VM_ERR_MISSING_PML4   = -9,
    VM_ERR_MISSING_PDPT   = -10,
    VM_ERR_MISSING_PD     = -11,
    VM_ERR_MISSING_PT     = -12
} vm_status_e;

typedef enum {
    PAGE_LVL_4K = 1,
    PAGE_LVL_2M = 2,
    PAGE_LVL_1G = 3
} vm_page_lvl_e;

#define PF_ERR_PRESENT  (1 << 0)
#define PF_ERR_WRITE    (1 << 1)
#define PF_ERR_USER     (1 << 2)
#define PF_ERR_INSTR    (1 << 4)

/* 动态虚拟内存布局边界控制块 */
typedef struct {
    uint64 user_map_start;
    uint64 user_map_end;

    uint64 direct_map_start;
    uint64 direct_map_end;

    uint64 vmalloc_start;
    uint64 vmalloc_end;

    uint64 vmemmap_start;
    uint64 vmemmap_end;

    uint64 io_map_start;
    uint64 io_map_end;

    uint64 percpu_vaddr_start;
    uint64 percpu_vaddr_end;

    uint64 efi_rts_start;
    uint64 efi_rts_end;

    uint64 module_start;
    uint64 module_end;

    uint64 kernel_start;
    uint64 kernel_end;
} vm_layout_t;

extern vm_layout_t vm_layout;

/*
 * 虚拟地址空间实例上下文（移除 vm_allocator_ops_t，体积极致紧凑）：
 */
typedef struct vm_space {
    uint64 cr3_root;     /* 顶层根页表 (PML4 / PML5) 的物理地址 */
    uint8  paging_level; /* 分页模式规格：4 (48 位) 或 5 (57 位) */
    uint16 pcid;         /* 进程上下文标识符 (PCID) */
    void  *lock;         /* 并发保护锁（预留 SMP 扩展） */
} vm_space_t;

extern vm_space_t kernel_space;

/* ========================================================================== */
/*                         核心公共 API 接口声明                              */
/* ========================================================================== */

/* 创建并初始化独立的虚拟地址空间（底层自动走 PMM 统一门面申请根页表） */
vm_status_e vm_space_init(vm_space_t *space, uint8 level, boolean clone_kernel);
vm_status_e vm_space_destroy(vm_space_t *space);
void        vm_space_switch(const vm_space_t *space);

/* VMM 内部软件控制位 */
#define SW_FLAG_COW             (1ULL << 9)
#define SW_FLAG_GUARD           (1ULL << 10)
#define SW_FLAG_OVERWRITE       (1ULL << 52)
#define SW_FLAG_FREE_OLD_PHYS   (1ULL << 59)
#define SW_FLAG_STRICT_HUGE     (1ULL << 55)

#define SW_FLAG_MAX_LEVEL_MASK  (3ULL << 53)
#define SW_FLAG_MAX_4K          (1ULL << 53)
#define SW_FLAG_MAX_2M          (2ULL << 53)
#define SW_FLAG_MAX_1G          (3ULL << 53)
#define GET_MAX_LEVEL(flags)    (((flags) & SW_FLAG_MAX_LEVEL_MASK) ? (((flags) & SW_FLAG_MAX_LEVEL_MASK) >> 53) : 1)

#define UNMAP_FLAG_NONE         0x00
#define UNMAP_FLAG_FREE_PHYS    0x01

vm_status_e vm_map_range(vm_space_t *space, uint64 vaddr, uint64 paddr, uint64 size, uint64 flags);
vm_status_e vm_unmap_range(vm_space_t *space, uint64 vaddr, uint64 size, uint32 flags);
vm_status_e vm_protect_range(vm_space_t *space, uint64 vaddr, uint64 size, uint64 new_flags);
vm_status_e vm_query(const vm_space_t *space, uint64 vaddr, uint64 *out_paddr,
                     uint64 *out_flags, vm_page_lvl_e *out_size);
vm_status_e vm_split_huge_page(vm_space_t *space, uint64 vaddr, vm_page_lvl_e from_lvl);