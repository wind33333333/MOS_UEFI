#include "../sched/task.h"
#include "slub.h"
#include "sched.h"
#include "sched_eevdf.h"
#include "../time/timer.h"
#include "../mm/percpu.h"

PERCPU task_t  *percpu_cur_task;               /* 当前正在本核运行的任务 */
PERCPU task_t  *percpu_idle_task;              /* 本核兜底空闲任务 (idle) */

// 外部汇编函数声明
void ret_from_fork();

// 全局原子自增生成器 (从 1 开始，0 永远留给 idle_task)
static volatile uint64 g_next_task_id = 0;

static inline uint64 alloc_task_id(void) {
    // 使用 x86 原生 LOCK XADD 指令完成无锁原子自增，绝对线程安全
    return atomic_add_fetch_64(&g_next_task_id, 1);
}


// 辅助函数：根据权重刷新逆乘数
static inline void calc_task_wmult(task_t *task) {
    uint64 w = task->weight ? task->weight : NICE_0_LOAD;
    task->w_mult = ((NICE_0_LOAD << WMULT_SHIFT) / w);
}

// 任务创建函数
task_t* create_kernel_task(void (*entry_point)(void), uint64 arg) {
    task_t *new_task = kmalloc(sizeof(task_t));
    void *stack = kmalloc(4096*4); // 分配一块内存作为栈

    // 1. 栈顶指针 (x86 栈是向下生长的，所以从高地址开始)
    uint64 *rsp = (uint64 *)((uint64)stack + 4096*4);

    // 2. 开始伪造案发现场 (顺序必须与 context_switch 里的 pop 严格逆序！)

    // (对应汇编最后的 ret 指令)
    *(--rsp) = (uint64)ret_from_fork;

    // 🌟 (对应汇编倒数第二条的 popfq 指令)
    // 0x202 代表默认开启 IF 中断标志位
    *(--rsp) = 0x202;

    // (对应汇编里的 6 个 popq 通用寄存器，逆序压入)
    *(--rsp) = 0; // rbp
    *(--rsp) = (uint64)entry_point; // rbx
    *(--rsp) = arg; // r12
    *(--rsp) = 0; // r13
    *(--rsp) = 0; // r14
    *(--rsp) = 0; // r15


    // 3. 记录这个精心伪造的栈顶地址
    new_task->cur_kernel_rsp = (uint64)rsp;
    new_task->state = TASK_READY;
    new_task->id = alloc_task_id();

    // =======================================================
    // 🌟 EEVDF 引擎初始化
    // =======================================================
    new_task->weight = NICE_0_LOAD;            // 默认公平权重
    calc_task_wmult(new_task);                 // 🌟 计算初始 w_mult
    new_task->time_slice = 10000000ULL;        // 10ms 基础配额

    // 严厉打击“出生特权”：虚拟时间直接对齐当前系统 Vtime
    new_task->v_eligible = this_cpu_read(&percpu_run_queue.vtime);

    new_task->v_deadline = 0;                  // 留给 enqueue 时计算
    new_task->min_v_deadline = 0;              // 留给 enqueue 时计算
    new_task->last_update_time = 0;            // 留给 schedule 调度时记录
    // =======================================================
    new_task->wake_up_ns = 0;

    return new_task;
}

extern vm_space_t kernel_space;

task_t* create_user_task(void *user_entry) {
    task_t *new_task = kmalloc(sizeof(task_t));
    void *kstack = kmalloc(4096 * 4);
    uint64 *rsp = (uint64 *)((uint64)kstack + 4096 * 4);

    vm_space_init(&new_task->vm_space, kernel_space.paging_level, TRUE);

    new_task->kernel_rsp_top = (uint64)rsp;

    uint64 user_stack_top = (kernel_space.paging_level == 5) ? 0x7FFFFFFFFFF000ULL : 0x7FFFFFFFF000ULL;

    // 映射 4K 用户代码段
    uint8 *user_mem = kzalloc(4096);
    // ⚠️ 注意：标准 memcpy 参数为 (dest, src, size)，确保目标地址在前
    asm_mem_cpy(user_mem, user_entry, 4096);
    vm_map_range(&new_task->vm_space, 0x400000, va_to_pa(user_mem), 4096, PAGE_USER_CODE);

    // 映射 4K 用户堆栈
    vm_map_range(&new_task->vm_space, user_stack_top - 0x1000, va_to_pa(kmalloc(4096)), 4096, PAGE_USER_DATA_RW);

    // =========================================================================
    // 1. 中断返回现场 (对应 iretq 硬件要求)
    // =========================================================================
    *(--rsp) = 0x23;                  // 用户态 SS
    *(--rsp) = user_stack_top;        // 用户态 RSP (对齐到页顶)
    *(--rsp) = 0x202;                 // RFLAGS (IF=1 开启中断)
    *(--rsp) = 0x2B;                  // 用户态 CS
    *(--rsp) = (uint64)0x400000;      // RIP

    // =========================================================================
    // 2. 中断号与错误码 (对应 addq $16, %rsp 跨过的 16 字节)
    // =========================================================================
    *(--rsp) = 0;                     // err_code
    *(--rsp) = 0;                     // int_no

    // =========================================================================
    // 3. 通用寄存器现场 (严格逆序对应 ret_from_fork 里的 15 个 popq 指令！)
    // ret_from_fork 顺序: pop r15 ... pop r8, rbp, rdi, rsi, rdx, rcx, rbx, rax
    // =========================================================================
    *(--rsp) = 0;                     // rax
    *(--rsp) = 0;                     // rbx
    *(--rsp) = 0;                     // rcx
    *(--rsp) = 0;                     // rdx
    *(--rsp) = 0;                     // rsi
    *(--rsp) = 0;                     // rdi
    *(--rsp) = 0;                     // rbp
    *(--rsp) = 0;                     // r8
    *(--rsp) = 0;                     // r9
    *(--rsp) = 0;                     // r10
    *(--rsp) = 0;                     // r11
    *(--rsp) = 0;                     // r12
    *(--rsp) = 0;                     // r13
    *(--rsp) = 0;                     // r14
    *(--rsp) = 0;                     // r15

    // =========================================================================
    // 4. 内核切栈现场 (严格逆序对应 context_switch 里的 7 个 pop + ret 指令！)
    // context_switch 顺序: pop r15, r14, r13, r12, rbx, rbp, popfq, ret
    // =========================================================================
    *(--rsp) = (uint64)ret_from_fork; // 对应 ret 指令弹出的 RIP
    *(--rsp) = 0x202;                 // 对应 popfq
    *(--rsp) = 0;                     // 对应 popq %rbp
    *(--rsp) = 0;                     // 对应 popq %rbx (0 代表用户态任务)
    *(--rsp) = 0;                     // 对应 popq %r12
    *(--rsp) = 0;                     // 对应 popq %r13
    *(--rsp) = 0;                     // 对应 popq %r14
    *(--rsp) = 0;                     // 对应 popq %r15

    // 记录伪造完毕后的内核栈顶
    new_task->cur_kernel_rsp = (uint64)rsp;

    new_task->id = alloc_task_id();
    new_task->state = TASK_READY;
    new_task->weight = NICE_0_LOAD;
    calc_task_wmult(new_task);
    new_task->time_slice = 10000000ULL;
    new_task->v_eligible = this_cpu_read(&percpu_run_queue.vtime);
    new_task->v_deadline = 0;
    new_task->min_v_deadline = 0;
    new_task->last_update_time = 0;
    new_task->wake_up_ns = 0;

    return new_task;
}

/**
 * @brief 动态修改任务权重 (相当于 Linux 的 nice 命令)
 * @param task 目标任务指针
 * @param new_weight 新的权重 (NICE_0_LOAD 为基准，越大优先级越高)
 */
void set_task_weight(task_t *task, uint64 new_weight) {
    if (!task || new_weight == 0) return; // 防呆保护

    uint64 flags;
    local_irq_save(&flags);

    // 1. 判断任务当前是否物理存在于 EEVDF 调度树中
    int on_rq = (task->state == TASK_READY);

    // 2. 🌟 核心铁律：如果任务在树上，绝对不能直接改！必须先拔下来！
    // 否则直接改权重会导致 Vd 发生变化，破坏增强红黑树的 min_v_deadline 结构。
    if (on_rq) {
        dequeue_task_eevdf(task);
    }

    // 3. 安全修改物理数据
    task->weight = new_weight;
    calc_task_wmult(task); // 🌟 计算初始 w_mult

    // 4. 将任务重新种回树上
    // enqueue_task_eevdf 内部会根据新的 weight，重新计算 v_deadline，并安全触发 O(log N) 增强修复
    if (on_rq) {
        enqueue_task_eevdf(task);
    }

    // 5. 抢占裁决：如果你修改的是当前正在 CPU 上跑的任务
    // 比如它的权重被降低了，那我们有理由怀疑此时树上可能存在比它更渴望 CPU 的任务。
    // 贴上抢占便签，强制它在下次中断退出时交出麦克风，走一遍 EEVDF 的 pick_next 裁决。
    if (task == this_cpu_read(&percpu_cur_task)) {
        task->flags |= TIF_NEED_RESCHED;
    }

    local_irq_restore(flags);
}

/**
 * @brief 动态修改任务的基础时间片配额
 * @param task 目标任务指针
 * @param new_slice_ns 新的时间片 (纳秒)
 */
void set_task_time_slice(task_t *task, uint64 new_slice_ns) {
    if (!task || new_slice_ns == 0) return;

    uint64 flags;
    local_irq_save(&flags);

    int on_rq = (task->state == TASK_READY);

    // 拔树
    if (on_rq) {
        dequeue_task_eevdf(task);
    }

    // 修改时间片 (影响 Vd 计算的另一个核心变量)
    task->time_slice = new_slice_ns;

    // 种树 (重新演算 Vd 并寻找新位置)
    if (on_rq) {
        enqueue_task_eevdf(task);
    }

    if (task == this_cpu_read(&percpu_cur_task)) {
        task->flags |= TIF_NEED_RESCHED;
    }

    local_irq_restore(flags);
}


void idle_task(void) {
    while(TRUE) {
        // 1. 关中断：锁死物理大门，防止在判断期间有中断闯入！
        asm_cli();

        // 2. 检查是否有任务需要抢占
        if (this_cpu_read(&percpu_cur_task->flags) & TIF_NEED_RESCHED) {
            // 如果有，赶紧开中断，并交出 CPU
            asm_sti();
            schedule();
        } else {
            // 3. 🌟 终极魔法：sti 和 hlt 的原子化结合！
            // 在 x86 架构中，sti 指令有一个神奇的特性：
            // 它不会立刻开启中断，而是会延迟一条指令生效！
            // 所以 sti 紧跟 hlt，CPU 会在进入 hlt 沉睡的同时，瞬间将大门打开。
            // 这样就绝对不会漏掉任何一个中断！
            asm_sti();
            asm_hlt();
        }
    }
}

void idle_task_init() {
    task_t *idle = kzalloc(sizeof(task_t));
    idle->id = 0; // 0号任务为系统空闲任务
    idle->state = TASK_RUNNING;
    idle->flags = TIF_NEED_RESCHED;
    idle->weight = NICE_0_LOAD;

    this_cpu_write(&idle,idle);
    this_cpu_write(&percpu_cur_task,idle);
    this_cpu_write(&percpu_run_queue.vtime,0);
    this_cpu_write(&percpu_sleep_queue.rb_leftmost,NULL);
    this_cpu_write(&percpu_sleep_queue.next_wake_ns,TIME_MAX_NS);

}
