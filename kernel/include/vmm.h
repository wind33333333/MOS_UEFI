#pragma once

#include "moslib.h"

/**
 * @file vmm.h
 * @brief MOS_UEFI 统一虚拟内存页操作子系统头文件
 *
 * 核心架构特性：
 *   1. 泛化级数支持：原生兼容 x86-64 标准 4 级分页（LA48 / PML4）与 5 级分页（LA57 / PML5）。
 *   2. 多粒度大页：支持 4 KiB 标准页、2 MiB 大页及 1 GiB 巨页映射与动态就地拆分。
 *   3. PMM 门面解耦：底层页表帧分配/回收直接走 PMM 统一静态分支门面，启动期 memblock 与运行期 Buddy 透明切换。
 *   4. 事务性与回滚：范围映射支持故障现场全自动回滚，杜绝页表残留与物理页泄漏。
 *   5. 延迟回收与树自修剪：解映射与覆写严格遵循「清 PTE -> 刷 TLB -> 延迟 pmm_free」，
 *      并后序自底向上回收全空中间页表，杜绝页表空悬与 SMP Use-After-Free 竞态。
 */

/* ========================================================================== */
/*                           内存页基础尺寸与对齐宏                           */
/* ========================================================================== */

/* --- 4 KiB 标准页（PT 级，位偏移 12） --- */
#define PAGE_4K_SHIFT            12                                            /* 4 KB 页内偏移位数 (2^12) */
#define PAGE_4K_SIZE             (1ULL << PAGE_4K_SHIFT)                       /* 4 KB 页字节大小 (4096 B) */
#define PAGE_4K_OFFSET_MASK      (PAGE_4K_SIZE - 1)                            /* 4 KB 页内偏移掩码 (0xFFF) */
#define PAGE_4K_MASK             (~PAGE_4K_OFFSET_MASK)                        /* 4 KB 页帧对齐掩码 */
#define PAGE_4K_ALIGN(addr)      (((uint64)(addr) + PAGE_4K_OFFSET_MASK) & PAGE_4K_MASK) /* 向上对齐至 4 KB 边界 */
#define PAGE_4K_ALIGN_DOWN(addr) ((uint64)(addr) & PAGE_4K_MASK)               /* 向下对齐至 4 KB 边界 */

/* --- 2 MiB 大页（PD 级，位偏移 21） --- */
#define PAGE_2M_SHIFT            21                                            /* 2 MB 页内偏移位数 (2^21) */
#define PAGE_2M_SIZE             (1ULL << PAGE_2M_SHIFT)                       /* 2 MB 大页字节大小 */
#define PAGE_2M_OFFSET_MASK      (PAGE_2M_SIZE - 1)                            /* 2 MB 页内偏移掩码 (0x1FFFFF) */
#define PAGE_2M_MASK             (~PAGE_2M_OFFSET_MASK)                        /* 2 MB 页帧对齐掩码 */
#define PAGE_2M_ALIGN(addr)      (((uint64)(addr) + PAGE_2M_OFFSET_MASK) & PAGE_2M_MASK) /* 向上对齐至 2 MB 边界 */
#define PAGE_2M_ALIGN_DOWN(addr) ((uint64)(addr) & PAGE_2M_MASK)               /* 向下对齐至 2 MB 边界 */

/* --- 1 GiB 巨页（PDPT 级，位偏移 30） --- */
#define PAGE_1G_SHIFT            30                                            /* 1 GB 页内偏移位数 (2^30) */
#define PAGE_1G_SIZE             (1ULL << PAGE_1G_SHIFT)                       /* 1 GB 巨页字节大小 */
#define PAGE_1G_OFFSET_MASK      (PAGE_1G_SIZE - 1)                            /* 1 GB 页内偏移掩码 (0x3FFFFFFF) */
#define PAGE_1G_MASK             (~PAGE_1G_OFFSET_MASK)                        /* 1 GB 页帧对齐掩码 */
#define PAGE_1G_ALIGN(addr)      (((uint64)(addr) + PAGE_1G_OFFSET_MASK) & PAGE_1G_MASK) /* 向上对齐至 1 GB 边界 */
#define PAGE_1G_ALIGN_DOWN(addr) ((uint64)(addr) & PAGE_1G_MASK)               /* 向下对齐至 1 GB 边界 */

/* ========================================================================== */
/*                           硬件 PTE 属性标志位                              */
/* ========================================================================== */

/* --- 基础访问权限位 --- */
#define HW_PAGE_P           (1ULL << 0)  /* Present：页表项有效标志（0 表示未映射，访问触发 #PF） */
#define HW_PAGE_RW          (1ULL << 1)  /* Read/Write：0 = 只读，1 = 可读写 */
#define HW_PAGE_US          (1ULL << 2)  /* User/Supervisor：0 = 仅内核 Ring0 可访问，1 = 允许用户态 Ring3 访问 */
#define HW_PAGE_NX          (1ULL << 63) /* No-Execute：禁止指令提取执行（需开启 IA32_EFER.NXE） */

/* --- 缓存策略位（与 IA32_PAT MSR 联合索引 8 项内存类型表） --- */
#define HW_PAGE_PWT         (1ULL << 3)  /* Page-Level Write-Through：PAT 索引位 0 */
#define HW_PAGE_PCD         (1ULL << 4)  /* Page-Level Cache Disable：PAT 索引位 1 */
#define HW_PAGE_4K_PAT      (1ULL << 7)  /* 4 KB 页专属 PAT 索引位 2（与大页的 HW_PAGE_PS 共用 bit 7） */
#define HW_PAGE_HUGE_PAT    (1ULL << 12) /* 2 MB / 1 GB 大页专属 PAT 索引位 2 */

/* --- 硬件状态与页粒度控制位 --- */
#define HW_PAGE_A           (1ULL << 5)  /* Accessed：硬件在页面被读/写时自动置 1 */
#define HW_PAGE_D           (1ULL << 6)  /* Dirty：硬件在页面被写入时自动置 1（仅叶子页有效） */
#define HW_PAGE_PS          (1ULL << 7)  /* Page Size：在 PD/PDPT 项置 1 表示 2 MB/1 GB 叶子大页 */
#define HW_PAGE_G           (1ULL << 8)  /* Global：全局页（切换 CR3 时不冲刷 TLB，需开启 CR4.PGE） */

/** 52 位物理页帧号提取掩码（提取 bit 12 .. bit 51 的 4 KB 对齐物理基址） */
#define PAGE_FRAME_MASK     0x000FFFFFFFFFF000ULL

/* ========================================================================== */
/*                      缓存策略预设 (PAT Profile Presets)                    */
/* ========================================================================== */

#define CACHE_WB    (0)                          /* Write-Back：常规 RAM 默认回写缓存（最高性能） */
#define CACHE_WC    (HW_PAGE_PWT)                /* Write-Combining：写合并（适用于显卡 Framebuffer 等突发写外设） */
#define CACHE_WUC   (HW_PAGE_PCD)                /* Weak Uncacheable (UC-)：弱非缓存（外设 MMIO 寄存器推荐默认） */
#define CACHE_UC    (HW_PAGE_PCD | HW_PAGE_PWT)  /* Strong Uncacheable (UC)：强非缓存（严格强序硬件访问） */

/* --- 内核态常用页面属性组合（均带 Global 位，减少进程切换 TLB 抖动） --- */
#define PAGE_KERNEL_CODE         (HW_PAGE_P | HW_PAGE_G | CACHE_WB)                            /* 内核代码段：只读可执行 (RX) */
#define PAGE_KERNEL_DATA_RO      (HW_PAGE_P | HW_PAGE_G | HW_PAGE_NX | CACHE_WB)               /* 内核只读数据：只读不可执行 (RO) */
#define PAGE_KERNEL_DATA_RW      (HW_PAGE_P | HW_PAGE_G | HW_PAGE_NX | HW_PAGE_RW | CACHE_WB)  /* 内核读写数据：读写不可执行 (RW) */
#define PAGE_KERNEL_MMIO_WUC     (HW_PAGE_P | HW_PAGE_G | HW_PAGE_NX | HW_PAGE_RW | CACHE_WUC) /* 外设 MMIO 寄存器 (WUC) */
#define PAGE_KERNEL_MMIO_WC      (HW_PAGE_P | HW_PAGE_G | HW_PAGE_NX | HW_PAGE_RW | CACHE_WC)  /* 外设显存/缓冲 (WC) */
#define PAGE_KERNEL_MMIO_UC      (HW_PAGE_P | HW_PAGE_G | HW_PAGE_NX | HW_PAGE_RW | CACHE_UC)  /* 强序外设 MMIO (UC) */

/* --- 用户态常用页面属性组合（带 US 位，不带 Global 位，支持 PCID 隔离） --- */
#define PAGE_USER_CODE           (HW_PAGE_P | HW_PAGE_US | CACHE_WB)                           /* 用户代码段：只读可执行 (RX) */
#define PAGE_USER_DATA_RO        (HW_PAGE_P | HW_PAGE_US | CACHE_WB | HW_PAGE_NX)              /* 用户只读数据：只读不可执行 (RO) */
#define PAGE_USER_DATA_RW        (HW_PAGE_P | HW_PAGE_US | CACHE_WB | HW_PAGE_NX | HW_PAGE_RW) /* 用户读写数据：读写不可执行 (RW) */

/**
 * 写入硬件 PTE 时允许保留的合法属性位掩码：
 *   包含全部标准硬件标志位 + 低位软件保留位 [bit 9..11] (0xE00)，
 *   自动剥离高位软件控制位（如 SW_FLAG_OVERWRITE / SW_FLAG_MAX_*），防止污染硬件保留位引发 #PF(RSVD)。
 */
#define PTE_WRITE_MASK  (HW_PAGE_P | HW_PAGE_RW | HW_PAGE_US | HW_PAGE_PWT | \
                         HW_PAGE_PCD | HW_PAGE_A | HW_PAGE_D | HW_PAGE_PS | \
                         HW_PAGE_G | HW_PAGE_4K_PAT | HW_PAGE_HUGE_PAT | HW_PAGE_NX | \
                         0x0000000000000E00ULL)

/* ========================================================================== */
/*                         类型定义与状态枚举                                 */
/* ========================================================================== */

/**
 * @brief VMM 操作返回状态码（>= 0 表示成功，< 0 表示各类错误）
 */
typedef enum {
    VM_SUCCESS            =  0,  /* 操作成功 */
    VM_SUCCESS_4K         =  1,  /* 操作成功（命中 4 KB 粒度） */
    VM_SUCCESS_2M         =  2,  /* 操作成功（命中 2 MB 粒度） */
    VM_SUCCESS_1G         =  3,  /* 操作成功（命中 1 GB 粒度） */
    VM_ERR_NOMEM          = -1,  /* 物理内存枯竭（无法分配中间页表或根页表） */
    VM_ERR_ALREADY_MAPPED = -2,  /* 目标虚拟区间已存在映射（且未指定 SW_FLAG_OVERWRITE） */
    VM_ERR_NOT_MAPPED     = -3,  /* 目标虚拟地址尚未建立有效映射 */
    VM_ERR_INVALID_ARGS   = -4,  /* 参数非法（尺寸为 0、未按 4 KB 对齐或违反严格大页约束） */
    VM_ERR_CANONICAL      = -5,  /* 虚拟地址违反当前 4/5 级分页的规范地址（Canonical）规则 */
    VM_ERR_SPLIT_FAILED   = -6,  /* 大页就地拆分失败 */
    VM_ERR_UNSUPPORTED    = -7,  /* 当前硬件或模式不支持该操作 */
    VM_ERR_MISSING_PML5   = -8,  /* 缺失 5 级页表项 (PML5E) */
    VM_ERR_MISSING_PML4   = -9,  /* 缺失 4 级页表项 (PML4E) */
    VM_ERR_MISSING_PDPT   = -10, /* 缺失 3 级页表项 (PDPTE) */
    VM_ERR_MISSING_PD     = -11, /* 缺失 2 级页表项 (PDE) */
    VM_ERR_MISSING_PT     = -12  /* 缺失 1 级页表项 (PTE) */
} vm_status_e;

/**
 * @brief x86-64 支持的叶子页映射粒度层级
 */
typedef enum {
    PAGE_LVL_4K = 1, /* 4 KiB 标准页（位于 PT，第 1 级） */
    PAGE_LVL_2M = 2, /* 2 MiB 大页（位于 PD，第 2 级，HW_PAGE_PS = 1） */
    PAGE_LVL_1G = 3  /* 1 GiB 巨页（位于 PDPT，第 3 级，HW_PAGE_PS = 1） */
} vm_page_lvl_e;

/* --- #PF (Page Fault, 异常号 14) 硬件压栈错误码位定义 --- */
#define PF_ERR_PRESENT  (1 << 0) /* 0 = 页不存在导致缺页；1 = 页存在但权限保护违例 */
#define PF_ERR_WRITE    (1 << 1) /* 0 = 读操作触发；1 = 写操作触发 */
#define PF_ERR_USER     (1 << 2) /* 0 = 内核态 (CPL=0) 触发；1 = 用户态 (CPL=3) 触发 */
#define PF_ERR_INSTR    (1 << 4) /* 1 = 指令提取触发（通常由 NX 位违例引起） */

/**
 * @brief 全局动态虚拟内存地址空间布局控制块
 *
 * 由 vm_layout_init() 在启动初期根据硬件 LA48 / LA57 分页能力动态初始化，
 * 各核心功能区之间均预留 Guard Hole 警戒空洞以阻断跨区越界访问。
 */
typedef struct {
    uint64 user_map_start;     /* 用户态低半区起始虚拟地址（保留低端空指针防线） */
    uint64 user_map_end;       /* 用户态低半区结束虚拟地址（LA48: 128 TB / LA57: 64 PB） */

    uint64 direct_map_start;   /* 物理内存线性直接映射区起点（va = pa + direct_map_start） */
    uint64 direct_map_end;     /* 物理内存线性直接映射区终点 */

    uint64 vmalloc_start;      /* vmalloc / memremap 离散动态映射区起点 */
    uint64 vmalloc_end;        /* vmalloc / memremap 离散动态映射区终点 */

    uint64 vmemmap_start;      /* 全局 struct page (page_t) 虚拟数组起点 */
    uint64 vmemmap_end;        /* 全局 struct page (page_t) 虚拟数组终点 */

    uint64 io_map_start;       /* ioremap 外设 MMIO 映射专区起点 */
    uint64 io_map_end;         /* ioremap 外设 MMIO 映射专区终点 */

    uint64 percpu_vaddr_start; /* 动态 Per-CPU 虚拟窗口总池起点（每核独占 128 MB 窗口） */
    uint64 percpu_vaddr_end;   /* 动态 Per-CPU 虚拟窗口总池终点 */

    uint64 efi_rts_start;      /* UEFI 运行时服务（Runtime Services）专属虚拟地址起点 */
    uint64 efi_rts_end;        /* UEFI 运行时服务专属虚拟地址终点 */

    uint64 module_start;       /* 内核动态模块 (KO) 加载区起点（位于顶部 2 GB 内） */
    uint64 module_end;         /* 内核动态模块加载区终点 */

    uint64 kernel_start;       /* 内核主镜像 (.text/.data/.bss) 虚拟地址起点（-mcmodel=kernel） */
    uint64 kernel_end;         /* 内核主镜像虚拟地址终点 */
} vm_layout_t;

extern vm_layout_t vm_layout;

/**
 * @brief 虚拟地址空间实例上下文（每个进程及内核本身各持有一个实例）
 */
typedef struct vm_space {
    uint64 cr3_root;     /* 顶层根页表（PML4 / PML5）的 4 KB 对齐物理地址 */
    uint8  paging_level; /* 分页层级规格：4（48 位虚拟地址）或 5（57 位虚拟地址） */
    uint16 pcid;         /* 进程上下文标识符（0..4095；为 0 时退化为传统 TLB 刷新） */
    void  *lock;         /* 地址空间并发保护锁指针（预留 SMP 扩展） */
} vm_space_t;

/** 全局内核主地址空间描述符 */
extern vm_space_t kernel_space;

/* ========================================================================== */
/*                    VMM 内部软件控制位（不写入硬件保留位）                   */
/* ========================================================================== */

/* --- 可写入硬件 PTE 低位可用位 [bit 9..11] 的软件标记 --- */
#define SW_FLAG_COW             (1ULL << 9)  /* 写时复制（Copy-on-Write）页标记（持久化存于 PTE bit 9） */
#define SW_FLAG_GUARD           (1ULL << 10) /* 警戒页标记（持久化存于 PTE bit 10） */

/* --- 仅在 vm_map_range() 入参期生效的高位控制标志（由 PTE_WRITE_MASK 剥离） --- */
#define SW_FLAG_OVERWRITE       (1ULL << 52) /* 允许覆写已有映射（默认遇到已有映射返回 VM_ERR_ALREADY_MAPPED） */
#define SW_FLAG_STRICT_HUGE     (1ULL << 55) /* 严格大页模式：若无法满足指定最大粒度则直接报错回滚 */
#define SW_FLAG_FREE_OLD_PHYS   (1ULL << 59) /* 配合 OVERWRITE 使用：覆写后在 TLB 刷新完成时延迟释放旧物理页（1G 巨页禁止） */

/* --- 映射允许贪心升阶的最大页粒度 [bit 53..54]（未设置时默认仅使用 4 KB 页） --- */
#define SW_FLAG_MAX_LEVEL_MASK  (3ULL << 53)
#define SW_FLAG_MAX_4K          (1ULL << 53) /* 最大允许 4 KiB 标准页 */
#define SW_FLAG_MAX_2M          (2ULL << 53) /* 允许自动贪心升阶至 2 MiB 大页 */
#define SW_FLAG_MAX_1G          (3ULL << 53) /* 允许自动贪心升阶至 1 GiB 巨页 */
#define GET_MAX_LEVEL(flags)    (((flags) & SW_FLAG_MAX_LEVEL_MASK) ? (((flags) & SW_FLAG_MAX_LEVEL_MASK) >> 53) : 1)

/* --- vm_unmap_range() 解映射回收行为标志 --- */
#define UNMAP_FLAG_NONE         0x00 /* 仅解除页表映射并修剪全空中间页表，不释放底层数据物理页（用于 MMIO/保留内存） */
#define UNMAP_FLAG_FREE_PHYS    0x01 /* 解除映射并在 TLB 刷新后延迟释放底层物理页（仅支持 4K/2M，1G 巨页严禁释放） */

/* ========================================================================== */
/*                         核心公共 API 接口声明                              */
/* ========================================================================== */

/**
 * @brief 创建并初始化一个新的虚拟地址空间
 *
 * @param space        待初始化的 vm_space_t 结构体指针
 * @param level        分页级数（仅支持 4 或 5）
 * @param clone_kernel 为 TRUE 时自动拷贝当前活跃 CR3 的高半区内核页表项（索引 256..511）
 * @return vm_status_e 成功返回 VM_SUCCESS，参数非法或 OOM 返回对应错误码
 */
vm_status_e vm_space_init(vm_space_t *space, uint8 level, boolean clone_kernel);

/**
 * @brief 销毁虚拟地址空间：释放全部用户态低半区映射、物理页与顶层根页表
 */
vm_status_e vm_space_destroy(vm_space_t *space);

/**
 * @brief 将当前 CPU 的 CR3 寄存器切换至目标地址空间的根页表
 */
void        vm_space_switch(const vm_space_t *space);

/**
 * @brief 将连续物理区间 [paddr, paddr + size) 映射至虚拟区间 [vaddr, vaddr + size)
 *
 * 要求 vaddr、paddr、size 均按 4 KB 对齐；失败时自动回滚已建立的部分映射。
 */
vm_status_e vm_map_range(vm_space_t *space, uint64 vaddr, uint64 paddr, uint64 size, uint64 flags);

/**
 * @brief 解除虚拟区间 [vaddr, vaddr + size) 的页表映射并自动修剪全空中间页表
 *
 * 严格保证「清 PTE -> 刷 TLB -> 延迟 pmm_free」时序；1G 巨页不支持 UNMAP_FLAG_FREE_PHYS。
 */
vm_status_e vm_unmap_range(vm_space_t *space, uint64 vaddr, uint64 size, uint32 flags);

/**
 * @brief 动态修改已映射区间 [vaddr, vaddr + size) 的读写/执行权限（RW / NX）
 *
 * 若区间仅覆盖某张 2M/1G 大页的一部分，自动先执行 vm_split_huge_page() 拆分再修改权限。
 */
vm_status_e vm_protect_range(vm_space_t *space, uint64 vaddr, uint64 size, uint64 new_flags);

/**
 * @brief 查询指定虚拟地址的映射结果（物理地址、有效 PTE 标志位及实际页粒度）
 *
 * @param space     目标地址空间
 * @param vaddr     待查询虚拟地址（无需页对齐，自动保留页内偏移）
 * @param out_paddr 输出对应物理地址（可传 NULL）
 * @param out_flags 输出 PTE 有效标志位（可传 NULL）
 * @param out_size  输出命中的页粒度（4K / 2M / 1G，可传 NULL）
 * @return vm_status_e 命中返回 VM_SUCCESS，未映射返回 VM_ERR_NOT_MAPPED
 */
vm_status_e vm_query(const vm_space_t *space, uint64 vaddr, uint64 *out_paddr,
                     uint64 *out_flags, vm_page_lvl_e *out_size);

/**
 * @brief 将指定虚拟地址所在的 1G (PAGE_LVL_1G) 或 2M (PAGE_LVL_2M) 大页就地拆分为 512 个下级子页项
 */
vm_status_e vm_split_huge_page(vm_space_t *space, uint64 vaddr, vm_page_lvl_e from_lvl);