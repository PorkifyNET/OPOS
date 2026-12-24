/*
 * 32-bit code inside a 64-bit Linux program, the way Wine runs 32-bit
 * Windows programs: the 0x23 code segment, an FS selector made with
 * set_thread_area, faults there delivered as signals, and all of it kept
 * across task switches.
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define ARCH_GET_FS 0x1003
#define LOW 0x20000000UL /* 32-bit code can only reach the low 4 GiB */
#define LOW_SIZE 0x20000UL
#define DATA (LOW + 0x4000)
#define STACK (LOW + LOW_SIZE - 64)
#define ENOSYS_RESULT ((uint32_t)-38)

/* Position-independent; copied to LOW. */
extern const char blob[], blob_end[], enter32[], spin32[], fault32[],
    fault32_skip[], syscall32[];
__asm__(
    ".text\n"
    "blob:\n"
    /* uint32_t enter32(target, stack, fs selector, arg, 64-bit FS base) */
    "enter32:\n"
    "    push %rbx; push %rbp; push %r12; push %r13; push %r14; push %r15\n"
    "    mov %rsp, %r12\n"
    "    mov %r8, %r13\n"
    "    mov %rsi, %rsp\n"
    "    sub $8, %rsp\n"
    "    mov %edi, (%rsp)\n"
    "    movl $0x23, 4(%rsp)\n"
    "    mov %ss, %eax\n"
    "    mov %eax, %ds\n"
    "    mov %eax, %es\n"
    "    mov %edx, %fs\n"
    "    lcall *(%rsp)\n"
    "    mov %r12, %rsp\n"
    "    mov %eax, %ebx\n"
    "    mov $158, %eax\n" /* arch_prctl(ARCH_SET_FS): musl's TLS again */
    "    mov $0x1002, %edi\n"
    "    mov %r13, %rsi\n"
    "    syscall\n"
    "    mov %ebx, %eax\n"
    "    pop %r15; pop %r14; pop %r13; pop %r12; pop %rbp; pop %rbx\n"
    "    ret\n"
    ".code32\n"
    /* Spins (ecx rounds) checking the selectors in edx and memory at
       %fs:0 (0 is a pointer to itself through DS). Returns 0 or a code. */
    "spin32:\n"
    "    mov %fs:0, %esi\n"
    "    mov %ss, %ebx\n"
    "1:  mov %fs, %eax\n"
    "    cmp %ax, %dx\n"
    "    jne 2f\n"
    "    mov %ds, %eax\n"
    "    cmp %ax, %bx\n"
    "    jne 3f\n"
    "    mov %es, %eax\n"
    "    cmp %ax, %bx\n"
    "    jne 3f\n"
    "    cmp %fs:0, %esi\n"
    "    jne 4f\n"
    "    cmp %esi, (%esi)\n"
    "    jne 5f\n"
    "    dec %ecx\n"
    "    jnz 1b\n"
    "    xor %eax, %eax\n"
    "    lret\n"
    "2:  mov $2, %eax\n"
    "    lret\n"
    "3:  mov $3, %eax\n"
    "    lret\n"
    "4:  mov $4, %eax\n"
    "    lret\n"
    "5:  mov $5, %eax\n"
    "    lret\n"
    /* The handler moves EIP to fault32_skip; still 32-bit there. */
    "fault32:\n"
    "    movl $1, 0x10\n"
    "    mov $1, %eax\n"
    "    lret\n"
    "fault32_skip:\n"
    "    mov %cs, %eax\n"
    "    cmp $0x23, %ax\n"
    "    jne 6f\n"
    "    xor %eax, %eax\n"
    "6:  lret\n"
    "syscall32:\n"
    "    mov $39, %eax\n"
    "    syscall\n"
    "    lret\n"
    ".code64\n"
    "blob_end:\n");

static uint32_t low(const char *symbol) {
    return (uint32_t)(LOW + (uintptr_t)(symbol - blob));
}

static int failures;
#define CHECK(c) do { if (!(c)) { \
    printf("FAIL %d %s\n", __LINE__, #c); failures++; } } while (0)

static volatile uint64_t seen_cs, seen_rip;
static volatile int bad_return;

static void on_signal(int number, siginfo_t *info, void *context) {
    (void)info;
    greg_t *regs = ((ucontext_t *)context)->uc_mcontext.gregs;
    seen_cs = (uint64_t)regs[REG_CSGSFS] & 0xffff;
    seen_rip = (uint64_t)regs[REG_RIP];
    if (number == SIGILL) {
        /* Intel processors have no syscall instruction in 32-bit code. */
        regs[REG_RIP] += 2;
        regs[REG_RAX] = ENOSYS_RESULT;
        return;
    }
    regs[REG_RIP] = bad_return ? 0x123456789000 : low(fault32_skip);
}

static int fs_selector(uint32_t entry, uint32_t base) {
    uint32_t *info = (uint32_t *)(DATA + 0x100);
    info[0] = entry;
    info[1] = base;
    info[2] = 0xfffff;
    info[3] = 0x51; /* 32-bit, limit in pages, useable */
    long result = 243;
    __asm__ volatile("int $0x80" : "+a"(result) : "b"(info) : "memory");
    return result == 0 ? (int)(info[0] * 8 + 3) : -1;
}

static uint32_t run32(const char *target, int selector, uint32_t rounds) {
    uint64_t fs_base = 0;
    syscall(SYS_arch_prctl, ARCH_GET_FS, &fs_base);
    return ((uint32_t (*)(uint32_t, uintptr_t, int, uint32_t, uint64_t))LOW)(
        low(target), STACK, selector, rounds, fs_base);
}

/* Own TLS entry and own memory: fails if another task's leak in. */
static uint32_t spin(uint32_t entry, uint32_t offset) {
    uint32_t base = (uint32_t)DATA + offset;
    *(volatile uint32_t *)(uintptr_t)base = base;
    int selector = fs_selector(entry, base);
    return selector < 0 ? 9 : run32(spin32, selector, 60000000);
}

static int child_status(pid_t pid) {
    int status = -1;
    return pid > 0 && waitpid(pid, &status, 0) == pid ? status : -1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (mmap((void *)LOW, LOW_SIZE, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != (void *)LOW) {
        printf("FAIL mmap\n");
        return 1;
    }
    memcpy((void *)LOW, blob, (size_t)(blob_end - blob));
    CHECK(mprotect((void *)LOW, 4096, PROT_READ | PROT_EXEC) == 0);

    pid_t other = fork();
    if (other == 0) {
        _exit((int)spin(13, 0x800));
    }
    pid_t null_segments = fork();
    if (null_segments == 0) {
        for (volatile uint32_t i = 0; i < 100000000; i++) {
            __asm__ volatile("mov %0, %%ds; mov %0, %%es" : : "r"(0));
        }
        _exit(0);
    }
    uint32_t spun = spin(12, 0);
    printf("spin %u\n", spun);
    CHECK(spun == 0);
    int status = child_status(other);
    printf("child spin %x\n", status);
    CHECK(status == 0);
    CHECK(child_status(null_segments) == 0);

    struct sigaction action = {0};
    action.sa_sigaction = on_signal;
    action.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGILL, &action, NULL);
    int selector = fs_selector(12, (uint32_t)DATA);
    CHECK(run32(fault32, selector, 0) == 0);
    CHECK(seen_cs == 0x23);
    CHECK(seen_rip == low(fault32));

    /* 32-bit code cannot go above 4 GiB: ends this process only. */
    pid_t pid = fork();
    if (pid == 0) {
        bad_return = 1;
        action.sa_flags |= SA_RESETHAND;
        sigaction(SIGSEGV, &action, NULL);
        (void)run32(fault32, selector, 0);
        _exit(0);
    }
    CHECK(child_status(pid) != 0);

    CHECK(run32(syscall32, selector, 0) == ENOSYS_RESULT);

    if (failures != 0) {
        printf("OPOS: musl segment test FAILED %d\n", failures);
        return 1;
    }
    printf("OPOS: musl segment test passed\n");
    return 0;
}
