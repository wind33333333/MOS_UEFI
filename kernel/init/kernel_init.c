#include "../include/moslib.h"
#include "memblock_init.h"
#include "vmm_init.h"
#include "buddy_init.h"
#include "slub_init.h"
#include "cpu_init.h"
#include "kpt_init.h"
#include "vmalloc_init.h"
#include "uefi_init.h"
#include "alternative_init.h"
#include "video_init.h"
#include "apic_init.h"
#include "../x64/cpu.h"
#include "printk.h"
#include "../x64/mtrr.h"
#include "../x64/apic_time.h"
#include "../include/bus.h"
#include "intr_init.h"
#include "buddy.h"
#include "slub.h"
#include "../include/ioapic.h"
#include "../drivers/hpet/hpet.h"
#include "../time/time_core.h"
#include "../sched/task.h"
#include "../sched/sched_eevdf.h"
#include "../time/timer.h"
#include "../mm/percpu.h"

task_t *task_a;
task_t *task_b;
task_t *task_c;
task_t *task_d;


// 全局纯内存计数器
volatile uint64 count_a = 0;
volatile uint64 count_b = 0;
volatile uint64 count_c = 0;

void thread_a() {
    while (1) {
        // color_printk(GREEN, BLACK, "A ");
        // uint64 i = 0xFFFF;
        // while(i--) {
        //     asm_pause();
        // }
        count_a++;
    }
}
void thread_b() {
    while (1) {
        // color_printk(YELLOW, BLACK, "B ");
        // uint64 i = 0xFFFF;
        // while(i--) {
        //     asm_pause();
        // }
        count_b++;
    }
}
void thread_c() {
    while (1) {
        // color_printk(RED, BLACK, "C ");
        // uint64 i = 0xFFFF;
        // while(i--) {
        //     asm_pause();
        // }
        count_c++;
    }
}

int64 sys_print(cpu_registers_t *regs) {
    (void)regs;
    color_printk(GREEN, BLACK, "1 Sec Report -> A: %ld, B: %ld, C: %ld\n",
                 count_a, count_b, count_c);
    return 0;
}

// 监控任务：绝对的裁判
void thread_monitor() {
    while(1) {
        // 睡 1 秒钟 (调用你写好的高精度红黑树休眠)
        ksleep_ms(1000);

        // 醒来后，打印三个人的“业绩”
        color_printk(WHITE, BLACK, "1 Sec Report -> A: %ld, B: %ld, C: %ld\n",
                     count_a, count_b, count_c);
    }
}


// 纯汇编编写的用户态代码，确保没有外部依赖和绝对地址跳转
void user_test_payload(void) {
    __asm__ volatile(
        // 1. 测试用户栈：写栈操作
        "movq $0xDEADBEEF, %rax\n\t"
        "pushq %rax\n\t"
        "popq %rbx\n\t"             // RBX 此时应该等于 0xDEADBEEF

        "2:\n\t"

        "movq $35,%rax \n\t"
        "movq $1000000,%rdi \n\t"
        "syscall \n\t"

        "movq $0,%rax \n\t"
        "syscall \n\t"

        "jmp 2b\n\t"
    );
}

task_t *user_task;

// PERCPU_FIRST cpu_control_block_t ccb = {0};
// PERCPU uint8 xxx[248*1024];
PERCPU uint8 yyy[256*1024 - 64];

void kernel_init(void) {
    asm_mem_set(_start_bss,0x0,_end_bss-_start_bss);    //初始化bss段
    vm_layout_init();                                           //规划虚拟内存空间初始化
    tmp_boot_info_init();                                       //boot_info映射虚拟地址空间
    output_init();                                              //初始化输出控制台
    idt_init();                                                 //中断描述符表初始化
    boot_exception_init();                                      //0-31号临时异常注册成功
    memblock_init();                                            //初始化启动内存分配器
    cpu_topo_init();                                            //cpu拓扑
    numa_node_init();                                           //numa节点初始化
    kpage_table_init();                                         //初始化正式内核页表
    percpu_static_init();                                       //percpu静态区初始化
    buddy_system_init();                                        //初始化伙伴系统
    page_t *p = buddy_alloc_pages(0);
    uint64 *i = pa_to_va(page_to_pa(p));
    buddy_free_pages(p);
    page_t *p1 = buddy_alloc_pages(0);

    uint64* per_x1 = alloc_percpu(uint64);
    uint64* per_x2 = alloc_percpu(uint64);
    uint64* per_x3 = alloc_percpu(uint64);
    uint64* per_x4 = alloc_percpu(uint64);
    uint64* per_x5 = alloc_percpu(uint64);
    uint64* per_x6 = alloc_percpu(uint64);

    free_percpu(per_x2);
    free_percpu(per_x4);
    free_percpu(per_x5);

    uint64* per_c1 = alloc_percpu_align(4096,0);
    uint64* per_c2 = alloc_percpu_align(4096,0);
    uint64* per_c3 = alloc_percpu_align(4096,0);
    uint64* per_c4 = alloc_percpu_align(4096,0);
    uint64* per_c5 = alloc_percpu_align(4096,0);
    uint64* per_c6 = alloc_percpu_align(4096,0);
    uint64* per_c7 = alloc_percpu_align(4096,0);
    uint64* per_c8 = alloc_percpu_align(4096,0);
    uint64* per_c9 = alloc_percpu_align(4096,0);
    uint64* per_c10 = alloc_percpu_align(4096,0);
    uint64* per_c11 = alloc_percpu_align(4096,0);
    uint64* per_c12 = alloc_percpu_align(4096,0);
    uint64* per_c13 = alloc_percpu_align(4096,0);
    uint64* per_c14 = alloc_percpu_align(4096,0);
    uint64* per_c15 = alloc_percpu_align(4096,0);
    uint64* per_c16 = alloc_percpu_align(4096,0);
    uint64* per_c17 = alloc_percpu_align(4096,0);
    uint64* per_c18 = alloc_percpu_align(4096,0);
    uint64* per_c19 = alloc_percpu_align(4096,0);
    uint64* per_c20 = alloc_percpu_align(4096,0);
    uint64* per_c21 = alloc_percpu_align(4096,0);
    uint64* per_c22 = alloc_percpu_align(4096,0);
    uint64* per_c23 = alloc_percpu_align(4096,0);
    uint64* per_c24 = alloc_percpu_align(4096,0);
    uint64* per_c25 = alloc_percpu_align(4096,0);
    uint64* per_c26 = alloc_percpu_align(4096,0);
    uint64* per_c27 = alloc_percpu_align(4096,0);
    uint64* per_c28 = alloc_percpu_align(4096,0);
    uint64* per_c29 = alloc_percpu_align(4096,0);
    uint64* per_c30 = alloc_percpu_align(4096,0);
    uint64* per_c31 = alloc_percpu_align(4096,0);
    uint64* per_c32 = alloc_percpu_align(4096,0);
    uint64* per_c33 = alloc_percpu_align(32*1024,0);
    uint64* per_c34 = alloc_percpu_align(32*1024,0);
    uint64* per_c35 = alloc_percpu_align(32*1024,0);
    uint64* per_c36 = alloc_percpu_align(31*1024,0);
    // uint64* per_c37 = alloc_percpu_align(4096,0);
    // uint64* per_c38 = alloc_percpu_align(4096,0);
    // uint64* per_c39 = alloc_percpu_align(4096,0);
    // uint64* per_c40 = alloc_percpu_align(4096,0);

    uint64* per_c37 = alloc_percpu_align(256,0);
    uint64* per_c38 = alloc_percpu_align(256,0);
    uint64* per_c39 = alloc_percpu_align(256,0);
    free_percpu(per_c38);
    uint64* per_c40 = alloc_percpu_align(512,0);


    free_percpu(per_c1);
    //free_percpu(per_c2);
    free_percpu(per_c3);
    //free_percpu(per_c4);
    //free_percpu(per_c5);
    free_percpu(per_c6);
    free_percpu(per_c7);
    free_percpu(per_c8);
    free_percpu(per_c9);
    free_percpu(per_c10);
    free_percpu(per_c11);
    free_percpu(per_c12);
    free_percpu(per_c13);
    free_percpu(per_c14);
    free_percpu(per_c15);
    free_percpu(per_c16);
    free_percpu(per_c17);
    free_percpu(per_c18);
    free_percpu(per_c19);
    free_percpu(per_c20);
    free_percpu(per_c21);
    free_percpu(per_c22);
    free_percpu(per_c23);
    free_percpu(per_c24);
    free_percpu(per_c25);
    free_percpu(per_c26);
    free_percpu(per_c27);
    free_percpu(per_c28);
    free_percpu(per_c29);
    free_percpu(per_c30);
    free_percpu(per_c31);
    //free_percpu(per_c32);
    // free_percpu(per_c33);
    // free_percpu(per_c34);
    // free_percpu(per_c35);
    // free_percpu(per_c36);
    free_percpu(per_c37);
    free_percpu(per_c38);
    free_percpu(per_c39);
    free_percpu(per_c40);

    while (1);

    slub_init();                                                //初始化slub内存分配器
    vmalloc_init();                                             //初始化vmalloc

    per_cpu_init();                                             //加载cpu资源
    per_cpu_alloc_resources();                                  //给所有cpu分配资源

    /////////////////////////////////////////////////////////////////////////////////////////////////////
    apic_table_init();                                          //apic表初始化
    video_mem_map();                                            //映射显存到虚拟地址空间
    ioapic_init();                                              //初始化ioapic
    hpet_init();                                                //hpet时钟和定时器初始化
    apic_time_init();                                           //apic时钟和定时器初始化
    timer_irq_init();                                           //定时器中断初始化
    bsp_backup_mtrr_state();                                    //备份mtrr

    apply_alternatives();                                       //动态修复指令
    efi_runtime_service_init();                                 //映射efi运行时服务到虚拟地址空间


    // 1. 创建两个新任务
    task_a = create_kernel_task(thread_a, 0);
    enqueue_task_eevdf(task_a);

    task_b = create_kernel_task(thread_b, 0);
    enqueue_task_eevdf(task_b);

    task_c = create_kernel_task(thread_c, 0);
    enqueue_task_eevdf(task_c);

    // task_d = create_kernel_task(thread_monitor, 0);
    // enqueue_task_eevdf(task_d);

    user_task = create_user_task(user_test_payload);
    enqueue_task_eevdf(user_task);

    idle_task();

    bus_init();                                                 //总线初始化
    ap_init();                                                  //初始化ap核


    while (1);
}
