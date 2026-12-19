#pragma once
#include "moslib.h"

/* =========================================================================
 * 1. NUMA 基础常量定义（逻辑 Node ID 统一采用 uint32）
 * ========================================================================= */


#define NUMA_NO_NODE              0xFFFFFFFFU /* 无效/未绑定逻辑 NUMA 节点哨兵值 */
#define NUMA_LOCAL_DISTANCE       10U         /* ACPI SLIT 规范基准：本节点访问距离 */
#define NUMA_REMOTE_DISTANCE      20U         /* 无 SLIT 表时的默认跨节点扁平访问距离 */
#define NUMA_UNREACHABLE_DISTANCE 255U        /* ACPI SLIT 规范：节点不可达距离 */

/* =========================================================================
 * 2. NUMA 物理内存领土与全局拓扑描述符（全动态分配，无编译期固定上限）
 * ========================================================================= */

/**
 * @brief SRAT 清洗后的单段连续 NUMA 物理内存区间描述符
 */
typedef struct {
    uint64  base;            /* 物理内存区间起始地址 */
    uint64  size;            /* 物理内存区间字节长度 */
    uint32  node_id;         /* 归属逻辑 NUMA 节点 ID（0 .. nr_possible_nodes - 1） */
    boolean is_hotpluggable; /* SRAT Flags Bit 1：是否支持热插拔 */
} numa_mem_region_t;

/**
 * @brief 全局动态 NUMA 拓扑控制块
 *
 * 所有变长数组均在启动早期由 parse_numa_node() 通过 memblock_alloc 按实测拓扑精确分配：
 *   - nr_possible_nodes：系统可能存在的逻辑节点上限（>= 1，含热插拔预留槽），启动后只读，
 *                        供 Buddy / SLUB 等下游子系统按此尺寸分配每节点元数据；
 *   - nr_online_nodes + online_bitmap：当前真正可用（含 Enabled CPU/Memory）的节点状态，
 *                        供内存分配回退与调度器负载均衡使用。
 */
typedef struct {
    /* 节点容量与在线状态 */
    uint32  nr_possible_nodes;          /* 全部可能存在的逻辑 NUMA 节点数（>= 1，启动后只读） */
    uint32  nr_online_nodes;            /* 当前在线的逻辑 NUMA 节点数（1 <= online <= possible） */
    uint64 *online_bitmap;              /* 在线节点位图，长度 ceil(nr_possible_nodes / 64) 个 uint64 */

    /* 热路径数组：逻辑 CPU ID -> 逻辑 NUMA Node ID（长度 nr_possible_cpus，未绑定为 NUMA_NO_NODE） */
    uint32 *cpu_lid_to_numa_map;

    /* 核心映射表：下标为逻辑 Node ID，内容为 ACPI SRAT 32-bit 物理 Proximity Domain（长度 nr_possible_nodes） */
    uint32 *phys_domain_table;

    /* 热路径一维扁平距离矩阵：元素为 ACPI SLIT 1 字节距离值，下标 [from * nr_possible_nodes + to] */
    uint8  *numa_distance;

    /* 经排序与重叠消毒后的 NUMA 物理内存区间数组（长度 numa_mem_count） */
    numa_mem_region_t *numa_mem_region;
    uint32             numa_mem_count;
} numa_info_t;

extern numa_info_t numa_info;

/* =========================================================================
 * 3. 启动期初始化入口与热路径内联查询原语
 * ========================================================================= */

/**
 * @brief 解析 ACPI SRAT / SLIT 并构建动态 NUMA 拓扑（无 SRAT 时自动兜底为单节点 UMA）
 */
void parse_numa_node(void);

/**
 * @brief O(1) 查询指定逻辑 CPU 所属的逻辑 NUMA 节点 ID
 *
 * @param cpu_lid 逻辑 CPU ID（0 .. cpu_info.nr_possible_cpus - 1）
 * @return uint32 逻辑 NUMA 节点 ID，未绑定返回 NUMA_NO_NODE
 */
static inline uint32 cpu_lid_to_numa_lid(uint32 cpu_lid) {
    return numa_info.cpu_lid_to_numa_map[cpu_lid];
}

/**
 * @brief O(1) 判断指定逻辑 NUMA 节点当前是否在线
 *
 * @param nid 逻辑 NUMA 节点 ID
 * @return boolean 在线返回 TRUE，离线或越界返回 FALSE
 */
static inline boolean numa_node_online(uint32 nid) {
    if (nid >= numa_info.nr_possible_nodes || numa_info.online_bitmap == NULL) {
        return FALSE;
    }
    return ((numa_info.online_bitmap[nid >> 6] & (1ULL << (nid & 63U))) != 0ULL)
           ? TRUE : FALSE;
}

/**
 * @brief 将指定逻辑 NUMA 节点标记为在线（幂等操作，自动维护 nr_online_nodes）
 *
 * @param nid 逻辑 NUMA 节点 ID
 */
static inline void numa_set_node_online(uint32 nid) {
    if (nid >= numa_info.nr_possible_nodes || numa_info.online_bitmap == NULL) {
        return;
    }
    uint32 word = nid >> 6;
    uint64 mask = 1ULL << (nid & 63U);
    if ((numa_info.online_bitmap[word] & mask) == 0ULL) {
        numa_info.online_bitmap[word] |= mask;
        numa_info.nr_online_nodes++;
    }
}

/**
 * @brief 将指定逻辑 NUMA 节点标记为离线（幂等操作，自动维护 nr_online_nodes）
 *
 * @param nid 逻辑 NUMA 节点 ID
 */
static inline void numa_clear_node_online(uint32 nid) {
    if (nid >= numa_info.nr_possible_nodes || numa_info.online_bitmap == NULL) {
        return;
    }
    uint32 word = nid >> 6;
    uint64 mask = 1ULL << (nid & 63U);
    if ((numa_info.online_bitmap[word] & mask) != 0ULL) {
        numa_info.online_bitmap[word] &= ~mask;
        numa_info.nr_online_nodes--;
    }
}

/**
 * @brief O(1) 查询两个逻辑 NUMA 节点间的 ACPI SLIT 访问距离
 *
 * @param from 源逻辑 NUMA 节点 ID
 * @param to   目标逻辑 NUMA 节点 ID
 * @return uint8 相对访问距离（本节点为 10，越界返回 255）
 */
static inline uint8 numa_node_distance(uint32 from, uint32 to) {
    if (from >= numa_info.nr_possible_nodes ||
        to   >= numa_info.nr_possible_nodes ||
        numa_info.numa_distance == NULL) {
        return NUMA_UNREACHABLE_DISTANCE;
    }
    return numa_info.numa_distance[(uint64)from * (uint64)numa_info.nr_possible_nodes + (uint64)to];
}