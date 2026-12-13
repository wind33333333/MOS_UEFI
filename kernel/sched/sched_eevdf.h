#pragma once
#include "moslib.h"
#include "task.h"

/* 每核 EEVDF 就绪队列 */
typedef struct run_queue_t {
    rb_root_t sched_tree;       /* EEVDF 就绪任务红黑树 (以虚拟截止时间 Ve 为 Key) */
    uint64    vtime;            /* 当前运行队列的虚拟时钟基准 (V) */
} run_queue_t;

extern run_queue_t  percpu_run_queue;

void enqueue_task_eevdf(task_t *task);
void dequeue_task_eevdf(task_t *task);
task_t* pick_next_task_eevdf(void);
void update_cur_task_eevdf(uint64 cur_ns);