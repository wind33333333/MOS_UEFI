#include "numa_node.h"

numa_info_t numa_info = {0};

/**
 * @brief O(1) 判断指定逻辑 NUMA 节点当前是否在线
 *
 * @param nid 逻辑 NUMA 节点 ID
 * @return boolean 在线返回 TRUE，离线或越界返回 FALSE
 */
boolean numa_node_online(uint32 nid) {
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
void numa_set_node_online(uint32 nid) {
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
void numa_clear_node_online(uint32 nid) {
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
uint8 numa_node_distance(uint32 from, uint32 to) {
    if (from >= numa_info.nr_possible_nodes ||
        to   >= numa_info.nr_possible_nodes ||
        numa_info.numa_distance == NULL) {
        return NUMA_UNREACHABLE_DISTANCE;
        }
    return numa_info.numa_distance[(uint64)from * (uint64)numa_info.nr_possible_nodes + (uint64)to];
}