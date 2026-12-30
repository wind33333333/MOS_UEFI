#pragma once

#define INIT_TEXT __attribute__((__section__(".init_text")))
#define INIT_RODATA __attribute__((__section__(".init_rodata")))
#define INIT_DATA __attribute__((__section__(".init_data")))

#define TEXT __attribute__((__section__(".text")))
#define RODATA __attribute__((__section__(".rodata")))
#define DATA __attribute__((__section__(".data")))


typedef unsigned char uint8;
typedef uint8 boolean;
typedef uint8 char8;
typedef unsigned short uint16;
typedef uint16 char16;
typedef unsigned int uint32;
typedef unsigned long long  uint64;
typedef char int8;
typedef short int16;
typedef int int32;
typedef long long int64;

extern char _start[];
extern char _start_init_text[];
extern char _end_init_text[];
extern char _start_init_rodata[];
extern char _end_init_rodata[];
extern char _init_percpu_static_va[];
extern char _start_percpu_static[];
extern char _end_percpu_static[];
extern char _start_init_data[];
extern char _end_init_data[];
extern char _start_init_bss[];
extern char _end_init_bss[];
extern char _start_text[];
extern char _end_text[];
extern char _start_rodata[];
extern char _end_rodata[];
extern char _start_data[];
extern char _end_data[];
extern char _start_bss[];
extern char _end_bss[];
extern char _end[];
extern uint64 tmp_pml4t[];
extern uint64 tmp_pml5t[];
extern uint8 tmp_paging_level;

#define BOCHS_DG()    __asm__ __volatile__ ("xchg %%bx,%%bx \n\t":: :);

#define NULL ((void *)0)
#define FALSE 0
#define TRUE 1

//取通过结构成员偏移量
#define OFFSETOF(type, member) ((uint8*)&((type*)0)->member)
//通过成员计算结构起始地址
#define CONTAINER_OF(ptr,type,member) (type*)((uint8*)ptr-OFFSETOF(type,member))

// 开启中断 (STI)
static inline void asm_sti(void) {
    __asm__ __volatile__("sti \n\t");
}

// 关闭中断 (CLI)
static inline void asm_cli(void) {
    __asm__ __volatile__("cli \n\t");
}

//停机
static inline void asm_hlt(void) {
    __asm__ __volatile__("hlt \n\t");
}


// 开启对用户态访问的支持 (STAC)
static inline void asm_stac(void) {
    __asm__ __volatile__("stac \n\t" ::: "memory");
}

// 关闭对用户态访问的支持 (CLAC)
static inline void asm_clac(void) {
    __asm__ __volatile__("clac \n\t" ::: "memory");
}

// CPU等待指令 (PAUSE)
static inline void asm_pause(void) {
    __asm__ __volatile__("pause \n\t" ::: "memory");
}

// 读写操作内存屏障 (MFENCE)
static inline void asm_mfence(void) {
    __asm__ __volatile__("mfence \n\t" ::: "memory");
}

// 写操作单独内存屏障 (SFENCE)
static inline void asm_sfence(void) {
    __asm__ __volatile__("sfence \n\t" ::: "memory");
}

// 读操作单独内存屏障 (LFENCE)
static inline void asm_lfence(void) {
    __asm__ __volatile__("lfence \n\t" ::: "memory");
}

//设置bit位
static inline uint64 asm_bts(uint64 var,uint64 nr) {
    __asm__ __volatile__(
    "btsq   %1,%0 \n\t"
    :"+r"(var)
    :"r"(nr)
    :"cc"
    );
    return var;
}

//清除bit位
static inline uint64 asm_btr(uint64 var,uint64 nr) {
    __asm__ __volatile__(
        "btrq   %1,%0 \n\t"
        :"+r"(var)
        :"r"(nr)
        :"cc"
        );
    return var;
}

//位测试
static inline boolean asm_bt(uint64 var,uint64 nr) {
    boolean cf;
    __asm__ __volatile__(
        "btq   %1, %2  \n\t"
        "setc  %0      \n\t"
        : "=r"(cf)
        : "r"(nr),"r"(var)
        : "cc"
    );
    return cf;
}

static inline uint64 asm_popcnt(uint64 var) {
    uint64 res;
    __asm__("popcntq %1, %0" : "=r"(res) : "rm"(var));
    return res;
}

//最低位为1是多少位
static inline uint8 asm_tzcnt(uint64 var) {
    uint64 result;
    __asm__ __volatile__(
        "tzcntq    %1,%0   \n\t"
        :"=r"(result)
        :"r"(var)
        :"cc");
    return (uint8)result;
}

//最高位为1是多少位
static inline uint8 asm_lzcnt(uint64 var) {
    uint64 result;
    __asm__ __volatile__(
        "lzcntq    %1,%0   \n\t"
        :"=r"(result)
        :"r"(var)
        :"cc");
    return (uint8)result;
}

static inline uint8 asm_tzcnt32(uint32 var) {
    uint64 result;
    __asm__ __volatile__(
        "tzcntl    %1,%0   \n\t"
        :"=r"(result)
        :"r"(var)
        :"cc");
    return (uint8)result;
}


static inline uint8 asm_lzcnt32(uint32 var) {
    uint32 result;
    __asm__ __volatile__(
        "lzcntl    %1,%0   \n\t"
        :"=r"(result)
        :"r"(var)
        :"cc");
    return (uint8)result;
}

/**
 * @brief 原子相加并返回旧值 (Atomic Fetch-and-Add)
 * @param ptr 目标内存指针 (必须 8 字节自然对齐)
 * @param val 要增加的步长 (可以为负数，实现原子递减)
 * @return 相加前内存中存放的旧值
 */
static inline uint64 atomic_fetch_add_64(volatile uint64 *ptr, uint64 val) {
    asm volatile(
        "lock xaddq %0, %1\n\t"
        : "+r" (val),       // %0: 输入要加的增量，输出保存旧值 (输入/输出复用寄存器)
          "+m" (*ptr)       // %1: 目标内存 (可读可写)
        :                   // 无纯输入参数
        : "memory", "cc"    // "memory" 告知编译器内存已被修改并构建屏障；"cc" 声明算术标志位被改动
    );
    return val;
}


/**
 * @brief 原子相加并返回新值 (Atomic Add-and-Fetch)
 * @return 累加生效后的新值
 */
static inline uint64 atomic_add_fetch_64(volatile uint64 *ptr, uint64 val) {
    return atomic_fetch_add_64(ptr, val) + val;
}


static inline uint32 atomic_fetch_add_32(volatile uint32 *ptr, uint32 val) {
    asm volatile(
        "lock xaddl %0, %1\n\t"
        : "+r" (val),
          "+m" (*ptr)
        :
        : "memory", "cc"
    );
    return val;
}


// 读取当前 RFLAGS 寄存器，存入 flags，然后关中断 (cli)
static inline void local_irq_save(uint64 *flags) {
    asm volatile( \
        "pushfq\n\t"        /* 将 RFLAGS 压入当前栈 */ \
        "popq %0\n\t"       /* 将栈顶弹出到 flags 变量中 */ \
        "cli\n\t"           /* Clear Interrupts (关中断) */ \
        : "=rm" (*flags)     /* 输出：可以是寄存器或内存 */ \
        : /* 无输入 */ \
        : "memory", "cc"    /* 破坏描述：内存和状态标志位 */ \
    );
}


// 恢复之前保存的 RFLAGS 状态 (如果原来是开的就开，原来是关的就继续关)
static inline void local_irq_restore(uint64 flags) {
        asm volatile( \
            "pushq %0\n\t"      /* 将之前保存的 flags 压栈 */ \
            "popfq\n\t"         /* 弹出到 RFLAGS 寄存器 */ \
            : /* 无输出 */ \
            : "rm" (flags)      /* 输入：之前保存的 flags */ \
            : "memory", "cc" \
        );
}


/**
 * @brief 自旋锁 (纯内联汇编 TTAS 实现)
 * @param lock 指向 32 位锁变量的指针 (0 表示空闲，1 表示被占用)
 */
static inline void spin_lock(uint32 *lock) {
    unsigned int tmp;

    __asm__ __volatile__ (
        "1:                         \n\t" // [外层循环] 对应你的外层 while (__sync_...)
        "movl       $1, %1          \n\t" // 准备数值 1 放入临时寄存器
        "xchgl %1, %0               \n\t" // 【原子交换】将 1 写入锁，并把锁的老值读入 %1 (tmp)
        "testl      %1, %1          \n\t" // 检查老值
        "jz         3f              \n\t" // 如果老值是 0 (Zero Flag 被置位)，说明抢到了！跳到标签 3 结束

        "2:                         \n\t" // [内层循环] 对应你的内层 while (*lock)
        "pause                      \n\t" // 降低 CPU 功耗，防止流水线冲刷惩罚
        "cmpl       $0, %0          \n\t" // 【只读嗅探】普通内存读，只在本地 L1 Cache 中查验
        "jne        2b              \n\t" // 如果锁还是 1 (不等于0)，跳回标签 2 继续 pause
        "jmp        1b              \n\t" // 锁变成 0 了！跳回标签 1，重新发起原子抢夺

        "3:                         \n\t" // 成功获取锁，退出内联汇编，进入临界区
        : "+m" (*lock), "=&r" (tmp)       // 输出部："+m" 表示内存既读又写，"=&r" 表示分配一个通用寄存器给 tmp
        :                                 // 输入部：无
        : "memory", "cc"                  // 破坏部："memory" 充当编译器屏障，"cc" 表示修改了状态标志位 (ZF等)
    );
}

static inline void spin_unlock(uint32 *lock) {
    __asm__ __volatile__ ("" ::: "memory");
    // 直接写 0 即可解锁 (在 x86 架构下，对对齐的 32 位整数赋值是天然原子的)
    *lock = 0;
}


// 关中断 + 加锁
static inline void spin_lock_irqsave(uint32 *lock, uint64 *flags) {
        local_irq_save(flags);
        spin_lock(lock);
}

// 解锁 + 恢复中断状态
static inline void spin_unlock_irqrestore(uint32 *lock, uint64 flags) {
    spin_unlock(lock);
    local_irq_restore(flags);
}



/**
 * @brief 高精度起跑线读表 (Start)
 */
static inline uint64 asm_rdtsc(void) {
    uint32 lo, hi;
    // lfence 充当起跑前的栅栏，防止乱序
    __asm__ __volatile__ (
        "lfence\n\t"
        "rdtsc"
        : "=a"(lo), "=d"(hi)
        :: "memory"
    );
    return ((uint64)hi << 32) | lo;
}

/**
 * @brief 高精度终点线读表 (End)
 * @param core_id (可选) 用来接收当前运行的核心号，不需要传 NULL
 */
static inline uint64 asm_rdtscp(void) {
    uint32 lo, hi;
    // rdtscp 自带前半段屏障，lfence 充当后半段屏障
    __asm__ __volatile__ (
        "rdtscp\n\t"
        "lfence"
        : "=a"(lo), "=d"(hi)
        :: "memory"
    );
    return ((uint64)hi << 32) | lo;
}



static inline uint64 asm_get_cr0(void) {
    uint64 cr0;
    __asm__ __volatile__(
            "movq   %%cr0,%0 \n\t"
            :"=r"(cr0)
            :
            : "memory"
            );
    return  cr0;
}

static inline void asm_set_cr0(uint64 value) {
    __asm__ __volatile__(
            "movq   %0,%%cr0 \n\t"
            :
            :"r"(value)
            : "memory"
            );
}


static inline uint64 asm_get_cr2(void) {
    uint64 cr2;
    __asm__ __volatile__(
            "movq   %%cr2,%0    \n\t"
            : "=r"(cr2)         // 输出：将 CR3 的值存入 value
            :                   // 无输入
            : "memory"          // 通知编译器：此操作可能影响内存
            );
    return cr2;
}

static inline uint64 asm_get_cr3(void) {
    uint64 cr3;
    __asm__ __volatile__(
            "movq   %%cr3,%0 \n\t"
            : "=r"(cr3)         // 输出：将 CR3 的值存入 value
            :                   // 无输入
            : "memory"          // 通知编译器：此操作可能影响内存
            );
    return cr3;
}

static inline void asm_set_cr3(uint64 value) {
    __asm__ __volatile__(
            "movq   %0,%%cr3 \n\t"
            :
            :"r"(value)
            : "memory"
            );
}

static inline uint64 asm_get_cr4(void) {
    uint64 cr4;
    __asm__ __volatile__(
            "movq   %%cr4,%0 \n\t"
            : "=r"(cr4)         // 输出：将 CR3 的值存入 value
            :                   // 无输入
            : "memory"          // 通知编译器：此操作可能影响内存
            );
    return cr4;
}

static inline void asm_set_cr4(uint64 value) {
    __asm__ __volatile__(
            "movq   %0,%%cr4 \n\t"
            :
            :"r"(value)
            : "memory"
            );
}

static inline uint64 asm_xgetbv(uint32 register_number) {
    uint64 xcr;
    __asm__ __volatile__(
            "xgetbv             \n\t"  // 执行 xgetbv 指令
            "shlq   $32,%%rdx   \n\t"
            "orq    %%rdx,%%rax \n\t"
            : "=a"(xcr)
            : "c"(register_number)                  // 输入 XCR 编号到 ECX
            : "memory"
            );
    return xcr;
}

static inline void asm_xsetbv(uint32 register_number,uint64 value) {
    __asm__ __volatile__(
            "xsetbv \n\t"
            :
            : "a"((uint32)(value & 0xFFFFFFFFUL)),"d"((uint32)(value >> 32)),"c"(register_number)
            : "memory"
            );
}


static inline void asm_wbinvd () {
    __asm__ __volatile__ ("wbinvd" : : : "memory");
}

/**
 * @brief 通用 CPUID 探测函数 (完整版，支持 Sub-leaf)
 * * @param leaf    主功能号 (传入 EAX)
 * @param subleaf 子功能号 (传入 ECX)
 * @param eax     返回的 EAX 值
 * @param ebx     返回的 EBX 值
 * @param ecx     返回的 ECX 值
 * @param edx     返回的 EDX 值
 */
static inline void asm_cpuid_count(uint32 leaf, uint32 subleaf,
                               uint32 *eax, uint32 *ebx,
                               uint32 *ecx, uint32 *edx)
{
    // GCC/Clang 内联汇编魔法
    // "=a", "=b", "=c", "=d" 分别强制编译器将结果输出到 eax, ebx, ecx, edx 寄存器
    // "a", "c" 强制编译器在执行 cpuid 前，将 leaf 放入 eax，subleaf 放入 ecx
    asm volatile("cpuid"
                 : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                 : "a"(leaf), "c"(subleaf)
                 : "memory");
}

/**
 * @brief 简易 CPUID 探测函数 (日常使用版，Sub-leaf 默认为 0)
 * * 大部分基础查询（如 0x1, 0x15, 0x16 等）不需要 subleaf，
 * 使用此宏/函数可以减少传参冗余。
 */
static inline void asm_cpuid(uint32 leaf,
                         uint32 *eax, uint32 *ebx,
                         uint32 *ecx, uint32 *edx)
{
    // 直接复用底层函数，强制 subleaf (ECX) 为 0
    asm_cpuid_count(leaf, 0, eax, ebx, ecx, edx);
}

// =================================================================
// 👑 附加赠品：极简单寄存器探测函数
// 如果你只关心某一个寄存器的返回值，用这些函数能让代码极其干净！
// =================================================================

static inline uint32 asm_cpuid_eax(uint32 leaf) {
    uint32 eax, ebx, ecx, edx;
    asm_cpuid(leaf, &eax, &ebx, &ecx, &edx);
    return eax;
}

static inline uint32 asm_cpuid_ebx(uint32 leaf) {
    uint32 eax, ebx, ecx, edx;
    asm_cpuid(leaf, &eax, &ebx, &ecx, &edx);
    return ebx;
}

static inline uint32 asm_cpuid_ecx(uint32 leaf) {
    uint32 eax, ebx, ecx, edx;
    asm_cpuid(leaf, &eax, &ebx, &ecx, &edx);
    return ecx;
}

static inline uint32 asm_cpuid_edx(uint32 leaf) {
    uint32 eax, ebx, ecx, edx;
    asm_cpuid(leaf, &eax, &ebx, &ecx, &edx);
    return edx;
}




// =========================================================================
// 1. 向下取整版：计算 (a * b) / c
//    硬件原生执行 64x64->128位乘法 与 128/64->64位除法，零 libgcc 依赖！
// =========================================================================
static inline uint64 asm_mul_div64(uint64 a, uint64 b, uint64 c) {
    uint64 quotient, rem;
    __asm__ volatile (
        "mulq %[b]\n\t"          // RDX:RAX = RAX(a) * b (128位无损乘积)
        "divq %[c]\n\t"          // RAX = RDX:RAX / c (商), RDX = 余数
        : "=a"(quotient), "=&d"(rem)
        : "a"(a), [b]"r"(b), [c]"r"(c)
        : "cc"
    );
    return quotient;
}

// =========================================================================
// 2. 向上取整版：计算 ceil((a * b) / c)
//    直接利用 divq 顺手算出的 RDX 余数判断进位，专供 APIC One-Shot 装填防早产！
// =========================================================================
static inline uint64 asm_mul_div64_ceil(uint64 a, uint64 b, uint64 c) {
    uint64 quotient, rem;
    __asm__ volatile (
        "mulq %[b]\n\t"
        "divq %[c]\n\t"
        : "=a"(quotient), "=&d"(rem)
        : "a"(a), [b]"r"(b), [c]"r"(c)
        : "cc"
    );
    // 如果余数 rem 不为 0，商自动 +1 向上取整，比 C 语言写 (a*b + c - 1)/c 更精简且绝不溢出！
    return (rem != 0) ? (quotient + 1) : quotient;
}

static inline void *asm_mem_cpy(void *To,void *From,  uint64 Num) {
    int d0, d1, d2;
    __asm__ __volatile__    (    "cld	\n\t"
                                 "rep	\n\t"
                                 "movsq	\n\t"
                                 "testb	$4,%b4	\n\t"
                                 "je	1f	\n\t"
                                 "movsl	\n\t"
                                 "1:\ttestb	$2,%b4	\n\t"
                                 "je	2f	\n\t"
                                 "movsw	\n\t"
                                 "2:\ttestb	$1,%b4	\n\t"
                                 "je	3f	\n\t"
                                 "movsb	\n\t"
                                 "3:	\n\t"
            :"=&c"(d0), "=&D"(d1), "=&S"(d2)
            :"0"(Num / 8), "q"(Num), "1"(To), "2"(From)
            :"memory"
            );
    return To;
}

static inline int asm_mem_cmp(void *FirstPart, void *SecondPart, uint64 Count) {
    register int __res;

    __asm__ __volatile__    (    "cld	\n\t"        //clean direct
                                 "repe	\n\t"        //repeat if equal
                                 "cmpsb	\n\t"
                                 "je	1f	\n\t"
                                 "movl	$1,	%%eax	\n\t"
                                 "jl	1f	\n\t"
                                 "negl	%%eax	\n\t"
                                 "1:	\n\t"
            :"=a"(__res)
            :"0"(0), "D"(FirstPart), "S"(SecondPart), "c"(Count)
            :
            );
    return __res;
}

static inline void *asm_mem_set(void *Address, uint8 C, uint64 Count) {
    int d0, d1;
    uint64 tmp = C * 0x0101010101010101UL;
    __asm__ __volatile__    (    "cld	\n\t"
                                 "rep	\n\t"
                                 "stosq	\n\t"
                                 "testb	$4, %b3	\n\t"
                                 "je	1f	\n\t"
                                 "stosl	\n\t"
                                 "1:\ttestb	$2, %b3	\n\t"
                                 "je	2f\n\t"
                                 "stosw	\n\t"
                                 "2:\ttestb	$1, %b3	\n\t"
                                 "je	3f	\n\t"
                                 "stosb	\n\t"
                                 "3:	\n\t"
            :"=&c"(d0), "=&D"(d1)
            :"a"(tmp), "q"(Count), "0"(Count / 8), "1"(Address)
            :"memory"
            );
    return Address;
}

static inline uint64 asm_reverse_find_qword(void *address, uint64 count, uint64 value) {
    uint64 result;
    // 明确加括号，消除 -Wparentheses 警告，并提前计算好尾地址
    uint64 end_addr = (uint64)address + ((count - 1) << 3);

    __asm__ __volatile__(
            "std\n\t"                // 设置 DF=1，逆向扫描
            "repnz\n\t"              // 假设你是要找某个值 (Not Zero/Not Equal 时继续循环)
            "scasq\n\t"
            "je 1f\n\t"              // 如果找到了 (ZF=1)，跳过 inc
            "inc %%rcx\n\t"          // 没找到时调整结果
            "1:\n\t"
            "cld\n\t"                // 🌟 核心保命指令：必须恢复 DF=0，否则整个内核会崩溃！
            : "=c" (result), "+D" (end_addr) // rcx 和 rdi 都是输出/输入
            : "a" (value), "0" (count)       // eax 是输入，rcx 初始值为 count
            : "memory", "cc"         // 声明内存和标志位被修改
    );
    return result;
}

static inline uint64 asm_forward_find_qword(void *address,uint64 count,uint64 value){
    uint64 result;
    __asm__ __volatile__(
            "repz                 \n\t"
            "scasq                \n\t"
            "je  1f               \n\t"
            "subq   %%rcx,%%rdx   \n\t"
            "movq   %%rdx,%%rcx   \n\t"
            "1:                   \n\t"
            :"=c"(result)
            :"a"(value),"c"(count),"d"(count),"D"(address)
            :"memory"
            );
    return result;
}

/* =========================================================================
 * 1. 字符串长度计算：asm_strlen / asm_strnlen
 * ========================================================================= */

/**
 * @brief 计算以 '\0' 结尾的字符串长度（不含末尾 '\0'，64 位安全）
 *
 * @param str 只读源字符串指针
 * @return uint64 字符串字节长度；str 为 NULL 时安全返回 0
 */
static inline uint64 asm_strlen(const char8 *str) {
    if (str == NULL) {
        return 0ULL;
    }

    uint64 len;
    __asm__ __volatile__(
        "cld\n\t"
        "repne\n\t"
        "scasb\n\t"               /* 从 rcx=~0ULL 起递减扫描，直至命中 al=0 ('\0') */
        "notq %0\n\t"             /* ~rcx = 扫描过的总字节数（含 '\0'） */
        "decq %0\n\t"             /* 减 1 剔除末尾 '\0' 即为实际长度 */
        : "=c"(len), "+D"(str)
        : "a"(0), "0"(~0ULL)      /* al=0 只读，rcx 初值置全 1 */
        : "memory", "cc"
    );
    return len;
}

/**
 * @brief 带最大长度上限的字符串长度计算（防未终止缓冲区越界触发 #PF）
 *
 * @param str     只读源字符串指针
 * @param max_len 允许扫描的最大字节数
 * @return uint64 若前 max_len 字节内存在 '\0' 则返回其长度，否则返回 max_len；NULL 返回 0
 */
static inline uint64 asm_strnlen(const char8 *str, uint64 max_len) {
    if (str == NULL || max_len == 0ULL) {
        return 0ULL;
    }

    const char8 *p   = str;
    uint64       rem = max_len;
    __asm__ __volatile__(
        "cld\n\t"
        "repne\n\t"
        "scasb\n\t"               /* 最多扫描 max_len 字节，命中 '\0' 或 rem==0 停止 */
        "jne 1f\n\t"              /* 若因 rem==0 退出（未命中 '\0'），p 正好停在 str+max_len */
        "decq %0\n\t"             /* 若命中 '\0'（ZF=1），scasb 多前进 1 字节，回退 1 位 */
        "1:\n\t"
        : "+D"(p), "+c"(rem)
        : "a"(0)
        : "memory", "cc"
    );
    return (uint64)(p - str);
}

/* =========================================================================
 * 2. 字符串拷贝与拼接：asm_strscpy / asm_strcpy / asm_strncpy / asm_strcat
 * ========================================================================= */

/**
 * @brief 内核推荐：安全定长字符串拷贝（对齐 Linux strscpy 语义）
 *
 * 核心特性：
 *   1. 只要 count > 0，100% 强制保证 dest 以 '\0' 结尾（绝不产生悬空未终止字符串）；
 *   2. 遇到源串 '\0' 立刻停止，不会像 strncpy 那样白白清零剩余缓冲区；
 *   3. 通过返回值明确告知调用方实际长度或是否发生截断。
 *
 * @param dest  目标缓冲区指针
 * @param src   只读源字符串指针（若为 NULL 且 count>0，会将 dest[0] 置 '\0' 并返回 -1）
 * @param count 目标缓冲区总字节大小（含末尾 '\0' 占位）
 * @return int64 成功未截断返回实际拷贝字节数（不含 '\0'）；参数非法或发生截断返回 -1
 */
static inline int64 asm_strscpy(char8 *dest, const char8 *src, uint64 count) {
    if (dest == NULL || count == 0ULL) {
        return -1LL;
    }
    if (src == NULL) {
        dest[0] = '\0';
        return -1LL;
    }

    char8       *d     = dest;
    const char8 *s     = src;
    uint64       avail = count - 1ULL; /* 为末尾 '\0' 强制预留 1 字节 */
    int64        res;

    __asm__ __volatile__(
        "cld\n\t"
        "1:\n\t"
        "testq %2, %2\n\t"        /* 检查剩余可写非 '\0' 字节名额（avail == 0?） */
        "jz 2f\n\t"               /* 名额用尽：跳去强制补 '\0' 并判定是否截断 */
        "lodsb\n\t"               /* al = *(uint8 *)s++ */
        "testb %%al, %%al\n\t"    /* 源串是否结束？ */
        "jz 3f\n\t"               /* 源串已结束：跳去补 '\0' 并计算拷贝长度 */
        "stosb\n\t"               /* *(uint8 *)d++ = al */
        "decq %2\n\t"             /* avail-- */
        "jmp 1b\n\t"

        "2:\n\t"
        "movb $0, (%0)\n\t"       /* 强制在 dest[count - 1] 写入 '\0' */
        "cmpb $0, (%1)\n\t"       /* 探测源串下一字节是否恰好也是 '\0' */
        "je 4f\n\t"               /* 恰好结束 -> 完整装下，未发生截断 */
        "movq $-1, %3\n\t"        /* 源串仍有剩余字节 -> 发生截断，返回 -1 */
        "jmp 5f\n\t"

        "3:\n\t"
        "movb $0, (%0)\n\t"       /* 写入终止符 '\0' */

        "4:\n\t"
        "movq %0, %3\n\t"
        "subq %4, %3\n\t"         /* res = d - dest（不含 '\0' 的实际拷贝长度） */

        "5:\n\t"
        : "+D"(d), "+S"(s), "+c"(avail), "=&r"(res) /* =&r 防止 res 与只读输入 %4 共用寄存器 */
        : "r"(dest)
        : "rax", "memory", "cc"
    );
    return res;
}

/**
 * @brief 标准字符串拷贝（自动包含末尾 '\0'，调用方须确保 dest 空间充足）
 *
 * @param dest 目标缓冲区指针
 * @param src  只读源字符串指针
 * @return char8* 始终返回原始目标基址 dest；任一参数为 NULL 或同址拷贝直接安全返回
 */
static inline char8 *asm_strcpy(char8 *dest, const char8 *src) {
    if (dest == NULL || src == NULL || dest == src) {
        return dest;
    }

    char8 *d = dest; /* 使用临时游标递增，保证最终返回原始 dest */
    __asm__ __volatile__(
        "cld\n\t"
        "1:\n\t"
        "lodsb\n\t"               /* al = *(uint8 *)src++ */
        "stosb\n\t"               /* *(uint8 *)d++ = al（遇到 '\0' 也会一并写入） */
        "testb %%al, %%al\n\t"
        "jne 1b\n\t"
        : "+S"(src), "+D"(d)
        :
        : "rax", "memory", "cc"
    );
    return dest;
}

/**
 * @brief 标准定长拷贝（保留标准 strncpy 语义：不足补零、超长不强制补 '\0'）
 *
 * @note  适用于拷贝无 '\0' 定长固件字段（如 ACPI 签名）；常规字符串拷贝请改用 asm_strscpy()。
 * @param dest  目标缓冲区指针
 * @param src   只读源字符串指针
 * @param count 精确写入的总字节数（0 时安全空操作）
 * @return char8* 始终返回原始目标基址 dest
 */
static inline char8 *asm_strncpy(char8 *dest, const char8 *src, uint64 count) {
    if (dest == NULL || src == NULL || count == 0ULL) {
        return dest;
    }

    char8 *d = dest;
    __asm__ __volatile__(
        "cld\n\t"
        "1:\n\t"
        "testq %2, %2\n\t"        /* 无符号判零，彻底避免最高位为 1 时误判负数 */
        "jz 2f\n\t"
        "decq %2\n\t"
        "lodsb\n\t"
        "stosb\n\t"
        "testb %%al, %%al\n\t"
        "jne 1b\n\t"

        /* 源串提前结束：此时 al==0 且 rcx 为剩余字节数，批量补零填满 count */
        "rep stosb\n\t"

        "2:\n\t"
        : "+S"(src), "+D"(d), "+c"(count)
        :
        : "rax", "memory", "cc"
    );
    return dest;
}

/**
 * @brief 标准字符串拼接（将 src 追加至 dest 末尾，自动保留末尾 '\0'）
 *
 * @param dest 目标缓冲区指针（须已有 '\0' 结尾且剩余空间充足）
 * @param src  待追加的源字符串指针
 * @return char8* 始终返回原始目标基址 dest
 */
static inline char8 *asm_strcat(char8 *dest, const char8 *src) {
    if (dest == NULL || src == NULL) {
        return dest;
    }

    char8  *d       = dest;
    uint8   al_val  = 0U;
    uint64  rcx_cnt = ~0ULL;

    __asm__ __volatile__(
        "cld\n\t"
        "repne\n\t"
        "scasb\n\t"               /* 扫描 dest 直至命中 '\0'（命中后 d 指向 '\0' 下一字节） */
        "decq %0\n\t"             /* 回退 1 字节，使后续拷贝恰好覆盖旧 '\0' */

        "1:\n\t"
        "lodsb\n\t"
        "stosb\n\t"
        "testb %%al, %%al\n\t"
        "jne 1b\n\t"
        : "+D"(d), "+S"(src), "+a"(al_val), "+c"(rcx_cnt)
        :
        : "memory", "cc"
    );
    return dest;
}

/* =========================================================================
 * 3. 字符串比较与安全判等：asm_strcmp / asm_strncmp / asm_str_equal
 * ========================================================================= */

/**
 * @brief 按无符号字节序比较两个字符串（对应标准 strcmp）
 *
 * 空指针约定：双 NULL 或同指针返回 0；仅左空返回 -1；仅右空返回 1。
 * @note  总线匹配或名称判等时若不希望双 NULL 视作相等，请使用 asm_str_equal()。
 */
static inline int32 asm_strcmp(const char8 *first, const char8 *second) {
    if (first == second) {
        return 0;
    }
    if (first == NULL) {
        return -1;
    }
    if (second == NULL) {
        return 1;
    }

    int32 res;
    __asm__ __volatile__(
        "cld\n\t"
        "1:\n\t"
        "lodsb\n\t"               /* al = (uint8)*second++ */
        "scasb\n\t"               /* 计算 al - (uint8)*first++ */
        "jne 2f\n\t"
        "testb %%al, %%al\n\t"
        "jne 1b\n\t"
        "xorl %%eax, %%eax\n\t"
        "jmp 3f\n\t"

        "2:\n\t"
        "movl $1, %%eax\n\t"      /* 先假设 first > second */
        "jb 3f\n\t"               /* 无符号借位 CF=1 表示 second < first，保持 +1 */
        "negl %%eax\n\t"          /* 否则 first < second，取反返回 -1 */

        "3:\n\t"
        : "=a"(res), "+D"(first), "+S"(second)
        :
        : "memory", "cc"
    );
    return res;
}

/**
 * @brief 按无符号字节序定长比较两个字符串（对应标准 strncmp）
 *
 * @param first  左操作字符串
 * @param second 右操作字符串
 * @param count  最大比较字节数（0 时直接返回 0）
 * @return int32 前 count 字节相等返回 0，否则返回 -1 或 1
 */
static inline int32 asm_strncmp(const char8 *first, const char8 *second, uint64 count) {
    if (count == 0ULL || first == second) {
        return 0;
    }
    if (first == NULL) {
        return -1;
    }
    if (second == NULL) {
        return 1;
    }

    int32 res;
    __asm__ __volatile__(
        "cld\n\t"
        "1:\n\t"
        "testq %3, %3\n\t"        /* 无符号判零：已比满 count 字节则相等 */
        "jz 2f\n\t"
        "decq %3\n\t"
        "lodsb\n\t"               /* al = (uint8)*second++ */
        "scasb\n\t"               /* 计算 al - (uint8)*first++ */
        "jne 3f\n\t"
        "testb %%al, %%al\n\t"
        "jne 1b\n\t"

        "2:\n\t"
        "xorl %%eax, %%eax\n\t"
        "jmp 4f\n\t"

        "3:\n\t"
        "movl $1, %%eax\n\t"
        "jb 4f\n\t"               /* 无符号比较：second < first -> 返回 +1 */
        "negl %%eax\n\t"          /* 否则 first < second -> 返回 -1 */

        "4:\n\t"
        : "=a"(res), "+D"(first), "+S"(second), "+c"(count)
        :
        : "memory", "cc"
    );
    return res;
}

/**
 * @brief 内核专用安全字符串判等（专用于总线 match / 设备名 / 兼容字符串匹配）
 *
 * @return boolean 两串均非 NULL 且内容完全一致返回 TRUE；任一为 NULL 或内容不同均返回 FALSE
 */
static inline boolean asm_str_equal(const char8 *a, const char8 *b) {
    if (a == NULL || b == NULL) {
        return FALSE;
    }
    return (asm_strcmp(a, b) == 0) ? TRUE : FALSE;
}

/** 从指定端口读取一个字节 */
static inline uint8 asm_io_in8(uint16 port) {
    uint8 value;
    __asm__ volatile("inb %1, %0"
                     : "=a"(value)
                     : "Nd"(port));
    return value;
}

/** 向指定端口写入一个字节 */
static inline void asm_io_out8(uint16 port, uint8 value) {
    __asm__ volatile("outb %0, %1"
                     :
                     : "a"(value), "Nd"(port));
}

/** 从指定端口读取一个双字（32位） */
static inline uint32 asm_io_in32(uint16 port) {
    uint32 value;
    __asm__ volatile("inl %1, %0"
                     : "=a"(value)
                     : "Nd"(port));
    return value;
}

/** 向指定端口写入一个双字（32位） */
static inline void asm_io_out32(uint16 port, uint32 value) {
    __asm__ volatile("outl %0, %1"
                     :
                     : "a"(value), "Nd"(port));
}


// 16 位大小端序转换
static inline uint16 asm_bswap16(uint16 var) {
    uint16 result;
    __asm__ __volatile__ (
        "rol $8,%0"
        : "=r" (result)  // 输出：result 存储转换后的值
        : "0" (var)      // 输入：var 作为初始值
    );
    return result;
}

// 32 位大小端序转换
static inline uint32 asm_bswap32(uint32 var) {
    uint32 result;
    __asm__ __volatile__ (
        "bswap %0"
        : "=r" (result)  // 输出：result 存储转换后的值
        : "0" (var)      // 输入：var 作为初始值
    );
    return result;
}

// 64 位大小端序转换
static inline uint64 asm_bswap64(uint64 var) {
    uint64 result;
    __asm__ __volatile__ (
        "bswap %0"
        : "=r" (result)  // 输出：result 存储转换后的值
        : "0" (var)      // 输入：var 作为初始值
    );
    return result;
}

/**
 * 将 UTF-16LE 原始字节流转换为 ASCII 字符串
 * * @param src      源数据指针 (UTF-16LE 编码)
 * @param src_len  源数据字节长度 (注意：是字节数，不是字符数)
 * @param dst      目标缓冲区
 * @param dst_len  目标缓冲区最大容量 (包含结束符空间)
 * @return         转换后的字符串长度 (不含结束符)
 */
uint8 utf16le_to_ascii(char *dst, uint16 *src, uint8 len) {
    if (!src || !dst || !len) {
        return 0;
    }

    uint8 i = 0;
    for (;i<len;i++) {
        uint16 val = src[i];
        dst[i] = (val >= 32 && val<= 126) ? (char)val : '?';
    }

    // 必须添加字符串结束符
    dst[i] = '\0';

    return i; // 返回实际转换的字符数
}

// 纯编译器屏障：告诉 GCC "不要把我上下的内存读写指令打乱重排，不要优化缓存变量"
static inline void compiler_barrier() {
    asm volatile("" ::: "memory");
}


// 对齐函数，确保 addr 按 align 对齐（align 为 2 的幂）
static inline uint64 align_up(uint64 value, uint64 align) {
    return (value + (align - 1)) & -align;
}

static inline uint64 align_down(uint64 value, uint64 align) {
    return value & -align;
}


int32 copy_from_user(void *kdst,const void *usrc,  uint32 size);

int32 copy_to_user(void *udst,const void *ksrc,  uint32 size);

int32 strncpy_from_user(char *kdst,const char *usrc, uint32 max_len);

/* =========================================================================
 * 内部辅助 1：检测当前是否运行在虚拟化 Hypervisor 环境中
 * 说明：CPUID 0x01 ECX Bit 31 为架构保留的 Hypervisor Present 标志位，
 *       QEMU / KVM / VMware 等虚拟化平台下恒为 1，物理真机恒为 0。
 * ========================================================================= */
static inline boolean cpu_in_hypervisor(void) {
    uint32 eax = 0, ebx = 0, ecx = 0, edx = 0;
    asm_cpuid(0x01, &eax, &ebx, &ecx, &edx);
    return (ecx & (1U << 31)) ? TRUE : FALSE;
}