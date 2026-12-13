#pragma once
#include "../x64/cpu_registers.h"
#include "moslib.h"
#include "rbtree.h"

/* 每核高精度睡眠定时队列 */
typedef struct sleep_queue_t {
    rb_root_t  sleep_tree;      /* 睡眠任务红黑树 (以 wake_up_ns 为 Key) */
    rb_node_t *rb_leftmost;     /* 缓存的最左节点指针 (O(1) 获取最近到期任务) */
    uint64     next_wake_ns;    /* 下一次最近唤醒绝对时间戳 (纳秒) */
} sleep_queue_t;

extern sleep_queue_t  percpu_sleep_queue;

// 任务微秒休眠
void ksleep_us(uint64 delay_us);

// 任务毫秒休眠
static inline void ksleep_ms(uint64 delay_ms) {
    ksleep_us(delay_ms * 1000ULL);
}

int64 sys_ksleep_us(cpu_registers_t *regs);

// 供调度器主动切栈时更新物理闹钟
void reprogram_timer_for_next_event(uint64 cur_ns);

void timer_irq_init(void);