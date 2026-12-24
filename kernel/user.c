#include <stddef.h>
#include <stdint.h>

#include "console.h"
#include "desktop.h"
#include "elf.h"
#include "initramfs.h"
#include "interrupts.h"
#include "keyboard.h"
#include "memory.h"
#include "paging.h"
#include "permissions.h"
#include "permission_grants.h"
#include "accounts.h"
#include "scheduler.h"
#include "notify.h"
#include "sound.h"
#include "cmos.h"
#include "net.h"
#include "timer.h"
#include "package.h"
#include "update.h"
#include "user.h"
#include "vfs.h"

#define PAGE_SIZE 4096
/*
 * The address space follows Linux's layout, so the low 4 GiB stay free
 * for programs that place things there themselves (Wine puts Windows
 * programs there, docs/windows-programs.md): PIE programs near
 * 0x555555554000, the dynamic linker and mmap from USER_MMAP_DEFAULT up,
 * and the stack near the top, below the range Wine reserves at
 * 0x7ffffe000000. Static non-PIE programs keep their own address
 * (usually 0x400000).
 */
#define USER_APP_MIN_ADDRESS 0x00400000ULL
#define USER_PIE_BASE 0x0000555555554000ULL
#define USER_STACK_ADDRESS 0x00007ffffcfff000ULL
/* Where the stack's top page was before; see the built-in programs. */
#define USER_LEGACY_STACK_ADDRESS 0x7ffff000ULL
#define USER_STACK_TOP (USER_STACK_ADDRESS + PAGE_SIZE)
/* The main thread's stack: USER_STACK_PAGES pages ending at
   USER_STACK_TOP. The top page (at USER_STACK_ADDRESS) holds argv,
   envp and the auxiliary vector. musl's resolver alone needs over 4 KiB. */
#define USER_STACK_PAGES 128
#define USER_STACK_BASE (USER_STACK_TOP - USER_STACK_PAGES * PAGE_SIZE)
#define USER_STACK_ARGUMENT_PAGE (USER_STACK_PAGES - 1)
#define USER_AT_NULL 0
#define USER_AT_PHDR 3
#define USER_AT_PHENT 4
#define USER_AT_PHNUM 5
#define USER_AT_PAGESZ 6
#define USER_AT_BASE 7
#define USER_AT_FLAGS 8
#define USER_AT_ENTRY 9
#define USER_AT_UID 11
#define USER_AT_EUID 12
#define USER_AT_GID 13
#define USER_AT_EGID 14
#define USER_AT_PLATFORM 15
#define USER_AT_HWCAP 16
#define USER_AT_CLKTCK 17
#define USER_AT_SECURE 23
#define USER_AT_RANDOM 25
#define USER_AT_HWCAP2 26
#define USER_AT_EXECFN 31
#define USER_CLOCK_TICKS_PER_SECOND 100
#define USER_SYSCALL_VECTOR 0x80
#define USER_SYSCALL_WRITE 1
#define USER_SYSCALL_EXIT 2
#define USER_SYSCALL_READ 3
#define USER_SYSCALL_SPAWN 4
#define USER_SYSCALL_WAIT 5
#define USER_WRITE_MAX 256
#define USER_READ_MAX 128
#define USER_HEAP_MAX_PAGES 8192
#define USER_IOV_MAX 16
#define USER_DESCRIPTOR_CAPACITY 1024
#define USER_FIRST_FILE_DESCRIPTOR 3
#define USER_OPEN_FILE_CAPACITY 1024
#define USER_PIPE_CAPACITY 256
#define USER_PIPE_BUFFER_CAPACITY 4096
#define USER_FILE_PATH_CAPACITY 256
#define USER_FILE_IO_MAX 4096
/* Reads and writes of disk files move up to this much per call. Each
   write call also updates the FAT, the directory entry and flushes the
   disk cache once, so 4 KiB calls made large files slow to save. */
#define USER_DISK_IO_MAX (1024 * 1024)
/* Sockets move at most this much per call (short reads/writes are
   normal for them). */
#define USER_SOCKET_IO_MAX 65536
/* Largest program file, and largest interpreter (musl's libc.so is
   about 0.7 MiB). Buffers grow in steps of USER_EXEC_IMAGE_STEP. */
#define USER_EXEC_IMAGE_STEP (1024 * 1024)
#define USER_EXEC_IMAGE_MAX (128 * 1024 * 1024)
#define USER_INTERPRETER_IMAGE_MAX (4 * 1024 * 1024)
/* argv, envp and their strings share the stack's top page with the
   auxiliary vector; a set that does not fit gives E2BIG. */
#define USER_EXEC_VECTOR_MAX 64
#define USER_EXEC_STRING_MAX 2048
/*
 * The mmap area is all of user space from USER_MMAP_BASE (Linux's
 * mmap_min_addr) to USER_ADDRESS_LIMIT, except the program's image,
 * heap and stack (user_mmap_blocked). Its page table is kept in chunk
 * pages, found through a three-level directory (user_mmap_slot); both
 * are allocated only for the parts a program maps. Mappings without an
 * address go from USER_MMAP_DEFAULT up, where the dynamic linker is
 * loaded too.
 */
#define USER_MMAP_BASE 0x10000ULL
#define USER_MMAP_DEFAULT 0x00007f0000000000ULL
#define USER_MMAP_MAX_PAGES ((USER_ADDRESS_LIMIT - USER_MMAP_BASE) / PAGE_SIZE)
#define USER_MMAP_CHUNK_PAGES (PAGE_SIZE / sizeof(struct user_mmap_entry))
#define USER_MMAP_CHUNKS (USER_MMAP_MAX_PAGES / USER_MMAP_CHUNK_PAGES + 1)
/* Each directory level indexes 512 entries: 3 levels cover 2^27 chunks. */
#define USER_MMAP_DIRECTORY_BITS 9
#define USER_MMAP_DIRECTORY_ENTRIES (1u << USER_MMAP_DIRECTORY_BITS)
#define USER_4GIB_PAGE ((0x100000000ULL - USER_MMAP_BASE) / PAGE_SIZE)
#define USER_MMAP_ANONYMOUS 0x20
#define USER_MMAP_PRIVATE 0x02
#define USER_MMAP_FIXED 0x10
#define USER_MMAP_FIXED_NOREPLACE 0x100000
/* MAP_DENYWRITE, MAP_EXECUTABLE, MAP_NORESERVE, MAP_POPULATE,
   MAP_NONBLOCK and MAP_STACK: accepted, nothing to do (pages are
   allocated at once). */
#define USER_MMAP_NO_EFFECT (0x800 | 0x1000 | 0x4000 | 0x8000 | 0x10000 \
                             | 0x20000)
#define USER_PROT_WRITE 0x02
#define USER_PROT_EXEC 0x04
#define USER_PROT_READ 0x01
#define USER_MMAP_RESERVED (1ULL << 62)
#define USER_MMAP_SHARED 0x01
/* In an mmap entry's flags: a MAP_SHARED page and its shared-page entry
   (bits 32-45). user_mmap_flags leaves them out; paging never sees them. */
#define USER_MMAP_SHARED_PAGE (1ULL << 61)
/* A MAP_PRIVATE page still on its file's shared page: mapped read-only
   until written, then copied (user_copy_on_write). Until then it shows
   later changes to the file, as on Linux; Wine relies on that for
   read-only views (wineserver's session memory). */
#define USER_MMAP_COPY_ON_WRITE (1ULL << 60)
#define USER_MMAP_SHARE_BITS (USER_MMAP_SHARED_PAGE | USER_MMAP_COPY_ON_WRITE \
                              | (0x3fffULL << 32))
#define USER_MMAP_SHARE_ENTRY(flags) ((size_t)(((flags) >> 32) & 0x3fff))
#define USER_ADDRESS_LIMIT 0x00007ffffffff000ULL
#define LINUX_CLONE_VM 0x00000100ULL
#define LINUX_CLONE_VFORK 0x00004000ULL
#define LINUX_CLONE_FS 0x00000200ULL
#define LINUX_CLONE_FILES 0x00000400ULL
#define LINUX_CLONE_SIGHAND 0x00000800ULL
#define LINUX_CLONE_THREAD 0x00010000ULL
#define LINUX_CLONE_SYSVSEM 0x00040000ULL
#define LINUX_CLONE_SETTLS 0x00080000ULL
#define LINUX_CLONE_PARENT_SETTID 0x00100000ULL
#define LINUX_CLONE_CHILD_CLEARTID 0x00200000ULL
#define LINUX_CLONE_DETACHED 0x00400000ULL
#define LINUX_CLONE_CHILD_SETTID 0x01000000ULL
#define LINUX_FUTEX_WAIT 0
#define LINUX_FUTEX_WAKE 1
#define LINUX_FUTEX_WAIT_BITSET 9
#define LINUX_FUTEX_WAKE_BITSET 10
#define LINUX_FUTEX_PRIVATE_FLAG 128
#define LINUX_FUTEX_CLOCK_REALTIME 256
#define LINUX_SIG_BLOCK 0
#define LINUX_SIG_UNBLOCK 1
#define LINUX_SIG_SETMASK 2
#define LINUX_SIGNAL_SET_SIZE 8
#define LINUX_SIGNAL_COUNT 64
#define LINUX_SIGKILL 9
#define LINUX_SIGCHLD 17
#define LINUX_SIGCONT 18
#define LINUX_SIGSTOP 19
#define LINUX_SIGURG 23
#define LINUX_SIGWINCH 28
#define LINUX_SIG_IGN 1
#define LINUX_SA_SIGINFO 0x00000004ULL
#define LINUX_SA_ONSTACK 0x08000000ULL
#define LINUX_SIGINFO_SIZE 128
#define LINUX_SA_RESTORER 0x04000000ULL
#define LINUX_SA_RESTART 0x10000000ULL
#define LINUX_SA_NODEFER 0x40000000ULL
#define LINUX_SA_RESETHAND 0x80000000ULL
#define LINUX_SIGNAL_RED_ZONE_SIZE 128
#define LINUX_ARCH_SET_FS 0x1002
#define LINUX_ARCH_GET_FS 0x1003
#define LINUX_ARCH_SET_GS 0x1001
#define LINUX_ARCH_GET_GS 0x1004
#define LINUX_CLOCK_REALTIME 0
#define LINUX_CLOCK_MONOTONIC 1
#define LINUX_UTS_FIELD_SIZE 65
#define LINUX_AT_FDCWD (-100)
#define LINUX_AT_REMOVEDIR 0x200
#define LINUX_O_ACCMODE 3
#define LINUX_O_RDONLY 0
#define LINUX_O_WRONLY 1
#define LINUX_O_RDWR 2
#define LINUX_O_CREAT 64
#define LINUX_O_EXCL 128
#define LINUX_O_TRUNC 512
#define LINUX_O_APPEND 1024
#define LINUX_O_DIRECTORY 65536
#define LINUX_O_CLOEXEC 524288
#define LINUX_O_NOCTTY 0x100
#define LINUX_O_NONBLOCK 0x800
#define LINUX_O_LARGEFILE 0x8000 /* always on for 64-bit files */
/* Accepted and ignored: O_NOFOLLOW (OPOS has no links), O_DSYNC and
   O_SYNC (every write reaches the disk), O_NOATIME (no access times). */
#define LINUX_O_NO_EFFECT (0x20000 | 0x1000 | 0x101000 | 0x40000)
#define LINUX_MODE_DIRECTORY 0040000
#define LINUX_MODE_CHARACTER 0020000
#define LINUX_MODE_FIFO 0010000
#define LINUX_MODE_REGULAR 0100000
#define LINUX_DIRECTORY_TYPE 4
#define LINUX_LINK_TYPE 10
#define LINUX_MODE_LINK 0120000
#define LINUX_O_NOFOLLOW 0x20000
#define LINUX_AT_SYMLINK_NOFOLLOW 0x100
#define LINUX_REGULAR_TYPE 8
#define KERNEL_CODE_SELECTOR 0x28
#define KERNEL_DATA_SELECTOR 0x30

struct exception_frame {
    uint64_t vector;
    uint64_t error_code;
    uint64_t instruction_pointer;
    uint64_t code_segment;
    uint64_t flags;
    uint64_t stack_pointer;
    uint64_t stack_segment;
};

_Static_assert(offsetof(struct exception_frame, instruction_pointer) == 16,
               "exception instruction pointer layout");
_Static_assert(offsetof(struct exception_frame, code_segment) == 24,
               "exception code segment layout");
_Static_assert(offsetof(struct exception_frame, stack_pointer) == 40,
               "exception stack frame layout");

struct syscall_frame {
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t r11;
    uint64_t r10;
    uint64_t r9;
    uint64_t r8;
    uint64_t rdi;
    uint64_t rsi;
    uint64_t rbp;
    uint64_t rbx;
    uint64_t rdx;
    uint64_t rcx;
    uint64_t rax;
    uint64_t vector;
    uint64_t error_code;
    uint64_t instruction_pointer;
    uint64_t code_segment;
    uint64_t flags;
    uint64_t user_stack;
    uint64_t stack_segment;
};

_Static_assert(offsetof(struct syscall_frame, rax) == 112, "syscall register frame layout");
_Static_assert(offsetof(struct syscall_frame, instruction_pointer) == 136,
               "syscall return frame layout");
_Static_assert(offsetof(struct syscall_frame, code_segment) == 144,
               "syscall privilege frame layout");

extern const uint8_t user_program_start[];
extern const uint8_t user_program_end[];
extern const uint8_t user_fault_program_start[];
extern const uint8_t user_fault_program_end[];
extern const uint8_t user_nx_program_start[];
extern const uint8_t user_nx_program_end[];
extern const uint8_t user_input_program_start[];
extern const uint8_t user_input_program_end[];
extern const uint8_t user_shell_program_start[];
extern const uint8_t user_shell_program_end[];
extern const uint8_t user_linux_read_program_start[];
extern const uint8_t user_linux_read_program_end[];
extern const uint8_t user_file_program_start[];
extern const uint8_t user_file_program_end[];
extern const uint8_t user_preempt_program_start[];
extern const uint8_t user_preempt_program_end[];
extern const uint8_t user_spawn_program_start[];
extern const uint8_t user_spawn_program_end[];
struct linux_syscall_frame;
extern uint64_t user_enter(uintptr_t entry, uintptr_t stack_top);
extern uint64_t user_linux_resume(const struct linux_syscall_frame *frame,
                                  uintptr_t stack_pointer);
extern void user_exit_trampoline(void);

enum user_process_state {
    USER_PROCESS_UNUSED,
    USER_PROCESS_RUNNING,
    USER_PROCESS_EXITED,
};

enum user_open_file_kind {
    USER_OPEN_FILE_VFS,
    USER_OPEN_FILE_PIPE_READ,
    USER_OPEN_FILE_PIPE_WRITE,
    USER_OPEN_FILE_SOCKET,
    /* /dev/null and friends, /etc/passwd and /etc/group: made by the
       kernel, not on disk (docs/linux-programs.md). */
    USER_OPEN_FILE_DEVICE,
};

static int64_t user_linux_getrandom(uintptr_t buffer, size_t length);

enum user_device {
    USER_DEVICE_NONE,
    USER_DEVICE_NULL,
    USER_DEVICE_ZERO,
    USER_DEVICE_FULL,
    USER_DEVICE_RANDOM,
    USER_DEVICE_URANDOM,
    USER_DEVICE_TTY,
    USER_DEVICE_PASSWD,
    USER_DEVICE_GROUP,
};

struct user_file_descriptor {
    bool used;
    uint32_t references;
    enum user_open_file_kind kind;
    bool directory;
    bool readable;
    bool writable;
    bool append;
    size_t offset;
    vfs_object_handle object;
    uint16_t pipe_slot;
    uint8_t device; /* enum user_device, for USER_OPEN_FILE_DEVICE */
    bool console_error; /* /dev/tty copied from stderr: error color */
    bool nonblocking;
    /* Sockets: SOCK_STREAM or SOCK_DGRAM, enum user_socket_state, the
       net.c handle (TCP connection, listener or UDP socket; -1 = none). */
    uint8_t socket_type;
    uint8_t socket_state;
    bool socket_read_shut;
    bool socket_write_shut;
    int socket_handle;
    uint16_t socket_port; /* bound TCP port before connect/listen */
    int socket_error;     /* pending SO_ERROR (negative errno) */
    uint8_t socket_peer_ip[4];
    uint16_t socket_peer_port;
    /* AF_UNIX (socket_family): pipe_slot receives, pipe_send_slot
       sends; unix_listener is the bound name's table index + 1. */
    uint8_t socket_family;
    uint16_t pipe_send_slot;
    uint8_t unix_listener;
    /* MAP_SHARED pages of this file: user_shares index + 1, or 0. */
    uint8_t share;
};

/* SCM_RIGHTS files in flight in an AF_UNIX pipe, given with the byte
   at stream position (open file slots, each holding a reference). */
#define USER_PIPE_RIGHTS 8
#define USER_PIPE_RIGHTS_FILES 8
struct user_pipe_rights {
    uint64_t position;
    uint64_t length; /* bytes of its message: a read stops after them */
    uint8_t count;
    uint16_t slots[USER_PIPE_RIGHTS_FILES];
};

struct user_pipe {
    bool used;
    uint32_t readers;
    uint32_t writers;
    size_t read_offset;
    size_t write_offset;
    size_t size;
    uint8_t data[USER_PIPE_BUFFER_CAPACITY];
    /* AF_UNIX only: bytes read and written so far, and the rights. */
    uint64_t read_total;
    uint64_t write_total;
    uint8_t rights_count;
    struct user_pipe_rights rights[USER_PIPE_RIGHTS];
    uint64_t rights_end; /* where the message with the last rights ends */
};

struct user_descriptor {
    bool used;
    bool closed;
    bool close_on_exec;
    uint16_t file_slot;
};

struct linux_syscall_frame {
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t rbp;
    uint64_t rbx;
    uint64_t r9;
    uint64_t r8;
    uint64_t r10;
    uint64_t rdx;
    uint64_t rsi;
    uint64_t rdi;
    uint64_t rax;
    uint64_t instruction_pointer;
    uint64_t flags;
    uint64_t fs_base;
};

struct user_image_segment {
    uintptr_t base;
    size_t page_index;
    size_t page_count;
    uint32_t flags;
};

struct linux_signal_action {
    uintptr_t handler;
    uint64_t flags;
    uintptr_t restorer;
    uint64_t mask;
};


/* One page of the mmap area: its physical page and paging flags
   (USER_MMAP_RESERVED: not mapped, PROT_NONE). Both 0: free. Page 0 with
   USER_MMAP_RESERVED: reserved without memory (an anonymous PROT_NONE
   mapping), which gets a zeroed page when mprotect makes it usable. */
struct user_mmap_entry {
    uint64_t page;
    uint64_t flags;
};

struct user_process {
    uint64_t id;
    enum user_process_state state;
    uint64_t fault_status;
    bool faulted;
    uint32_t file_mode_mask; /* umask */
    volatile bool kill_requested;
    /* exit_group with other threads alive: they end with this status. */
    volatile bool group_exit;
    uint64_t group_status;
    char name[32];
    /* The program file's path, for readlink("/proc/self/exe"). */
    char exe_path[USER_FILE_PATH_CAPACITY];
    size_t exe_path_length;
    bool elf_image;
    uintptr_t initial_break;
    uintptr_t current_break;
    uintptr_t heap_base;
    uint64_t heap_pages[USER_HEAP_MAX_PAGES];
    size_t heap_page_count;
    /* Physical address of the top mmap directory (0: none yet), whose
       leaves hold the chunk pages. Read and change entries with
       user_mmap_page/user_mmap_flags/user_mmap_set. */
    uint64_t mmap_root;
    uint64_t address_space;
    struct user_image_segment image_segments[ELF_MAX_LOAD_SEGMENTS];
    size_t image_segment_count;
    uint64_t image_pages[ELF_MAX_SEGMENT_PAGES];
    size_t image_page_count;
    uint64_t stack_pages[USER_STACK_PAGES];
    size_t cwd_length;
    char cwd[USER_FILE_PATH_CAPACITY];
    struct user_descriptor descriptors[USER_DESCRIPTOR_CAPACITY];
    struct linux_signal_action signal_actions[LINUX_SIGNAL_COUNT];
    size_t active_threads;
    /* Who the program runs as; checked on every path it touches. */
    struct permission_identity identity;
};

/* An iretq frame, then rcx and r11 (interrupts.S reads these offsets). */
struct user_full_return {
    uint64_t rip, cs, rflags, rsp, ss, rcx, r11;
};

struct user_thread {
    bool active;
    uint64_t id;
    struct user_process *process;
    uintptr_t clear_child_tid;
    uintptr_t robust_list;
    uint64_t signal_mask;
    uint64_t pending_signals;
    /* rt_sigsuspend: the mask to restore once a signal is handled. */
    bool suspend_restore;
    uint64_t suspend_mask;
    /* sigaltstack; size 0: none. */
    uintptr_t alt_stack;
    size_t alt_stack_size;
    /* This syscall returns with every register, through iretq. */
    bool full_return;
    struct user_full_return full;
};

static int64_t user_linux_signal_return(struct user_thread *thread,
                                        struct linux_syscall_frame *frame);
static int64_t user_linux_sigaltstack(struct user_thread *thread,
                                      uintptr_t new_address,
                                      uintptr_t old_address);

struct user_thread_job {
    bool active;
    uint64_t task_id;
    uint64_t thread_id;
    struct user_process *process;
    uintptr_t stack_pointer;
    uintptr_t clear_child_tid;
    uintptr_t robust_list;
    uint64_t signal_mask;
    uint64_t gs_base;
    uint64_t tls[3];
    struct linux_syscall_frame frame;
};

struct user_futex_queue {
    bool used;
    struct user_process *process;
    uintptr_t address;
    size_t waiters;
    /* Counts wakes, so a waiter tells a wake from its timeout. */
    size_t woken;
};

enum user_child_state {
    USER_CHILD_UNUSED,
    USER_CHILD_RUNNING,
    USER_CHILD_FINISHED,
};

struct user_child_job {
    uint64_t handle;
    uint64_t parent_process_id;
    uint64_t task_id;
    enum user_program program;
    size_t path_length;
    char path[USER_FILE_PATH_CAPACITY];
    bool elf_image;
    bool forked;
    uintptr_t fork_stack_pointer;
    struct linux_syscall_frame fork_frame;
    uint64_t fork_signal_mask;
    uint64_t fork_gs_base;
    uint64_t fork_tls[3];
    size_t cwd_length;
    char cwd[USER_FILE_PATH_CAPACITY];
    struct permission_identity identity;
    volatile enum user_child_state state;
    bool started;
    uint64_t process_id;
    uint64_t exit_status;
};

static uint64_t next_process_id = 1;
static struct user_process process_slots[SCHEDULER_TASK_CAPACITY];
static struct user_file_descriptor open_files[USER_OPEN_FILE_CAPACITY];
static struct user_pipe pipes[USER_PIPE_CAPACITY];
/*
 * execve and program starts read the whole executable, and its PT_INTERP
 * interpreter, here. Each task has one buffer of each kind, allocated on
 * first use with 1 MiB and grown in 1 MiB steps to the largest file the
 * task has loaded. The contiguous allocator only carves fresh blocks, so
 * a replaced buffer's pages go back one by one as single pages.
 */
enum user_image_kind {
    USER_IMAGE_PROGRAM,
    USER_IMAGE_INTERPRETER,
    USER_IMAGE_KINDS,
};
static uint8_t *user_image_buffers[USER_IMAGE_KINDS][SCHEDULER_TASK_CAPACITY];
static uint64_t user_image_physical[USER_IMAGE_KINDS][SCHEDULER_TASK_CAPACITY];
static size_t user_image_capacity[USER_IMAGE_KINDS][SCHEDULER_TASK_CAPACITY];
static const size_t user_image_max[USER_IMAGE_KINDS] = {
    USER_EXEC_IMAGE_MAX, USER_INTERPRETER_IMAGE_MAX,
};

static bool user_image_buffer_reserve(enum user_image_kind kind,
                                      size_t task_slot, size_t needed) {
    if (task_slot >= SCHEDULER_TASK_CAPACITY
        || needed > user_image_max[kind]) {
        return false;
    }
    uint8_t **buffer = &user_image_buffers[kind][task_slot];
    uint64_t *buffer_physical = &user_image_physical[kind][task_slot];
    size_t *buffer_capacity = &user_image_capacity[kind][task_slot];
    if (*buffer != NULL && *buffer_capacity >= needed) {
        return true;
    }
    size_t capacity = (needed + USER_EXEC_IMAGE_STEP - 1)
        / USER_EXEC_IMAGE_STEP * USER_EXEC_IMAGE_STEP;
    if (capacity == 0) {
        capacity = USER_EXEC_IMAGE_STEP;
    }
    uint64_t physical = physical_pages_alloc_contiguous(capacity / PAGE_SIZE);
    if (physical == 0) {
        return false;
    }
    if (*buffer != NULL) {
        for (size_t i = 0; i < *buffer_capacity / PAGE_SIZE; i++) {
            (void)physical_page_free(*buffer_physical + i * PAGE_SIZE);
        }
    }
    *buffer_physical = physical;
    *buffer = physical_page_to_hhdm(physical);
    *buffer_capacity = capacity;
    return true;
}

/* A task keeps its buffers for the next program, but not one grown past
   USER_IMAGE_KEEP for a big program: that goes back once loaded. */
#define USER_IMAGE_KEEP (4 * 1024 * 1024)
static void user_image_buffers_trim(size_t task_slot) {
    if (task_slot >= SCHEDULER_TASK_CAPACITY) {
        return;
    }
    for (size_t kind = 0; kind < USER_IMAGE_KINDS; kind++) {
        size_t capacity = user_image_capacity[kind][task_slot];
        if (user_image_buffers[kind][task_slot] == NULL
            || capacity <= USER_IMAGE_KEEP) {
            continue;
        }
        uint64_t physical = user_image_physical[kind][task_slot];
        for (size_t i = 0; i < capacity / PAGE_SIZE; i++) {
            (void)physical_page_free(physical + i * PAGE_SIZE);
        }
        user_image_buffers[kind][task_slot] = NULL;
        user_image_physical[kind][task_slot] = 0;
        user_image_capacity[kind][task_slot] = 0;
    }
}

/* Reads a file into the task's buffer of that kind: 0, or -2 (missing),
   -7 (larger than the kind's maximum), -12 (no memory). */
static int64_t user_read_image(enum user_image_kind kind, size_t task_slot,
                               const char *path, size_t path_length,
                               uint8_t **image, size_t *image_size) {
    *image = NULL;
    *image_size = 0;
    if (!user_image_buffer_reserve(kind, task_slot, USER_EXEC_IMAGE_STEP)) {
        return -12;
    }
    size_t size = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (vfs_read_file(path, path_length,
                          user_image_buffers[kind][task_slot],
                          user_image_capacity[kind][task_slot], &size)) {
            *image = user_image_buffers[kind][task_slot];
            *image_size = size;
            return 0;
        }
        if (size <= user_image_capacity[kind][task_slot]) {
            return -2;
        }
        if (size > user_image_max[kind]) {
            return -7;
        }
        if (!user_image_buffer_reserve(kind, task_slot, size)) {
            return -12;
        }
    }
    return -2;
}

static int64_t user_read_exec_image(size_t task_slot, const char *path,
                                    size_t path_length, uint8_t **image,
                                    size_t *image_size) {
    return user_read_image(USER_IMAGE_PROGRAM, task_slot, path, path_length,
                           image, image_size);
}

struct user_load_pages {
    uint64_t image_physical[ELF_MAX_SEGMENT_PAGES];
    uint8_t *image_buffers[ELF_MAX_SEGMENT_PAGES];
    uint64_t interpreter_physical[ELF_MAX_SEGMENT_PAGES];
    uint8_t *interpreter_buffers[ELF_MAX_SEGMENT_PAGES];
};
static struct user_load_pages *user_load_scratch[SCHEDULER_TASK_CAPACITY];
static struct user_child_job child_jobs[SCHEDULER_TASK_CAPACITY - 1];
static struct user_thread user_threads[SCHEDULER_TASK_CAPACITY];
static struct user_thread_job thread_jobs[SCHEDULER_TASK_CAPACITY - 1];
static struct user_futex_queue futex_queues[SCHEDULER_TASK_CAPACITY];
static uint64_t next_child_handle = 1;

/* The task's page lists for loading a program, cleared: too big for the
   kernel stack, so allocated (1 MiB) when a task first loads one and kept.
   NULL: no memory. */
static struct user_load_pages *user_load_pages_begin(size_t task_slot) {
    if (user_load_scratch[task_slot] == NULL) {
        uint64_t physical = physical_pages_alloc_contiguous(
            (sizeof(struct user_load_pages) + PAGE_SIZE - 1) / PAGE_SIZE);
        if (physical == 0) {
            return NULL;
        }
        user_load_scratch[task_slot] = physical_page_to_hhdm(physical);
    }
    *user_load_scratch[task_slot] = (struct user_load_pages) {0};
    return user_load_scratch[task_slot];
}

/* A process's name for the Task Manager: the last part of its path. */
static void user_set_process_name(struct user_process *process,
                                  const char *path, size_t length) {
    process->exe_path_length = 0;
    if (path != NULL && length < sizeof(process->exe_path)) {
        for (size_t i = 0; i < length; i++) {
            process->exe_path[i] = path[i];
        }
        process->exe_path_length = length;
    }
    size_t start = 0;
    for (size_t i = 0; i < length; i++) {
        if (path[i] == '/') {
            start = i + 1;
        }
    }
    size_t used = 0;
    if (path == NULL || start == length) {
        static const char builtin[] = "BUILT-IN";
        for (; builtin[used] != '\0'; used++) {
            process->name[used] = builtin[used];
        }
    } else {
        for (size_t i = start; i < length && used + 1 < sizeof(process->name);
             i++) {
            process->name[used++] = path[i];
        }
    }
    process->name[used] = '\0';
}

/* Wakes every thread of a process from its waits (see
   scheduler_interrupt_task); they then end on the way back to user mode. */
static void user_process_interrupt_threads(struct user_process *process) {
    for (size_t slot = 0; slot < SCHEDULER_TASK_CAPACITY; slot++) {
        if (user_threads[slot].active
            && user_threads[slot].process == process
            && slot != scheduler_current_slot()) {
            scheduler_interrupt_task(slot);
        }
    }
}

static uint64_t user_random_sequence = 0x6a09e667f3bcc909ULL;
static const uint8_t *user_elf_image;
static size_t user_elf_image_size;

static int64_t user_spawn_child(struct user_process *parent,
                                uint64_t program_selector,
                                const char *path, size_t path_length);
static int64_t user_wait_child(struct user_process *parent, uint64_t handle,
                               uint64_t *process_id);
static int64_t user_wait_linux_child(struct user_process *parent,
                                     int64_t requested_process_id,
                                     uint32_t *wait_status, bool no_hang);
static void user_orphan_children(uint64_t parent_process_id);
static int64_t user_linux_kill(struct user_process *process,
                               int64_t target, uint64_t signal_number);
static struct user_process *user_running_process(uint64_t process_id);
static bool user_process_signal_one(struct user_process *process,
                                    uint64_t signal_number);

/* Waiters in poll, select and socket calls (user_socket_wait). Pipe and
   AF_UNIX changes wake them at once; network sockets are polled each
   tick. */
static uint8_t user_socket_event;

static void user_poll_wake(void) {
    scheduler_wake_event(&user_socket_event);
}
static struct user_process *user_running_process(uint64_t process_id);
static bool user_may_signal(const struct user_process *sender,
                            const struct user_process *receiver);
static void user_console_write(uint64_t file_descriptor, const char *data,
                               size_t length);
static void user_child_worker(void *argument);
static void user_thread_worker(void *argument);
static struct user_file_descriptor *user_file_descriptor(
    struct user_process *process, uint64_t descriptor);
static int64_t user_pipe_write(struct user_file_descriptor *file,
                               const uint8_t *buffer, size_t length,
                               bool user_buffer);

static uint64_t user_random_fallback(void) {
    uint32_t low;
    uint32_t high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    uint64_t value = ((uint64_t)high << 32) | low;
    value ^= timer_ticks();
    value ^= __atomic_add_fetch(&user_random_sequence,
                                0x9e3779b97f4a7c15ULL,
                                __ATOMIC_RELAXED);
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

static bool user_rdrand_supported(void) {
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;
    __asm__ volatile ("cpuid"
                      : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                      : "a"(1), "c"(0));
    return (ecx & (1u << 30)) != 0;
}

static uint32_t user_cpu_hwcap(void) {
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;
    __asm__ volatile ("cpuid"
                      : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                      : "a"(1), "c"(0));
    return edx;
}

static uint64_t user_random_word(bool hardware_random) {
    if (hardware_random) {
        for (size_t attempt = 0; attempt < 10; attempt++) {
            uint64_t value;
            uint8_t ready;
            __asm__ volatile ("rdrand %0; setc %1"
                              : "=r"(value), "=qm"(ready));
            if (ready != 0) {
                return value;
            }
        }
    }
    return user_random_fallback();
}

static void user_fill_random(uint8_t destination[16]) {
    bool hardware_random = user_rdrand_supported();
    uint64_t first = user_random_word(hardware_random);
    uint64_t second = user_random_word(hardware_random);
    for (size_t i = 0; i < sizeof(first); i++) {
        destination[i] = (uint8_t)(first >> (i * 8));
        destination[sizeof(first) + i] = (uint8_t)(second >> (i * 8));
    }
}

static bool allocate_user_pages(size_t count, uint64_t physical_pages[],
                                uint8_t *page_buffers[]) {
    for (size_t i = 0; i < count; i++) {
        physical_pages[i] = physical_page_alloc();
        if (physical_pages[i] == 0) {
            for (size_t j = 0; j < i; j++) {
                physical_page_free(physical_pages[j]);
                physical_pages[j] = 0;
            }
            return false;
        }
        page_buffers[i] = physical_page_to_hhdm(physical_pages[i]);
        if (page_buffers[i] == NULL) {
            for (size_t j = 0; j <= i; j++) {
                physical_page_free(physical_pages[j]);
                physical_pages[j] = 0;
            }
            return false;
        }
    }

    return true;
}

static void zero_user_pages(size_t count, uint8_t *page_buffers[]) {
    for (size_t i = 0; i < count; i++) {
        for (size_t j = 0; j < PAGE_SIZE; j++) {
            page_buffers[i][j] = 0;
        }
    }
}

static size_t map_user_pages(uintptr_t base, const uint64_t physical_pages[],
                             size_t count, uint64_t flags) {
    size_t mapped = 0;
    while (mapped < count
           && paging_map_page(base + mapped * PAGE_SIZE,
                              physical_pages[mapped], flags)) {
        mapped++;
    }
    return mapped;
}

static bool release_user_pages(uintptr_t base, uint64_t physical_pages[],
                               size_t count, size_t mapped_count);

static uint64_t user_segment_paging_flags(uint32_t flags) {
    uint64_t paging_flags = PAGING_USER;
    if ((flags & ELF_SEGMENT_WRITE) != 0) {
        paging_flags |= PAGING_WRITABLE | PAGING_NO_EXECUTE;
    } else if ((flags & ELF_SEGMENT_EXECUTE) == 0) {
        paging_flags |= PAGING_NO_EXECUTE;
    }
    return paging_flags;
}

static bool map_elf_plan(const struct elf_load_plan *plan,
                         const uint64_t physical_pages[],
                         size_t mapped_pages[ELF_MAX_LOAD_SEGMENTS]) {
    if (plan == NULL || physical_pages == NULL || mapped_pages == NULL) {
        return false;
    }
    for (size_t i = 0; i < plan->segment_count; i++) {
        const struct elf_load_segment *segment = &plan->segments[i];
        mapped_pages[i] = map_user_pages(
            segment->mapping_base, physical_pages + segment->page_index,
            segment->page_count, user_segment_paging_flags(segment->flags));
        if (mapped_pages[i] != segment->page_count) return false;
    }
    return true;
}

static bool elf_plan_permissions_valid(const struct elf_load_plan *plan) {
    if (plan == NULL) return false;
    for (size_t i = 0; i < plan->segment_count; i++) {
        const struct elf_load_segment *segment = &plan->segments[i];
        size_t size = segment->page_count * PAGE_SIZE;
        bool writable = (segment->flags & ELF_SEGMENT_WRITE) != 0;
        bool executable = (segment->flags & ELF_SEGMENT_EXECUTE) != 0;
        if (!paging_user_range_valid(segment->mapping_base, size,
                                     writable, executable)
            || (writable && paging_user_range_valid(
                    segment->mapping_base, size, false, true))
            || (executable && paging_user_range_valid(
                    segment->mapping_base, size, true, false))) return false;
    }
    return true;
}

static bool release_elf_plan_pages(
    const struct elf_load_plan *plan, uint64_t physical_pages[],
    const size_t mapped_pages[ELF_MAX_LOAD_SEGMENTS]) {
    if (plan == NULL || physical_pages == NULL || mapped_pages == NULL) {
        return false;
    }
    bool released = true;
    for (size_t i = 0; i < plan->segment_count; i++) {
        const struct elf_load_segment *segment = &plan->segments[i];
        if (!release_user_pages(segment->mapping_base,
                                physical_pages + segment->page_index,
                                segment->page_count, mapped_pages[i])) {
            released = false;
        }
    }
    return released;
}

static bool release_user_pages(uintptr_t base, uint64_t physical_pages[],
                               size_t count, size_t mapped_count) {
    bool released = true;
    for (size_t i = 0; i < count; i++) {
        bool unmapped = i >= mapped_count
            || paging_unmap_page(base + i * PAGE_SIZE, NULL);
        if (!unmapped) {
            released = false;
            continue;
        }
        if (physical_pages[i] != 0 && !physical_page_free(physical_pages[i])) {
            released = false;
        }
        physical_pages[i] = 0;
    }
    return released;
}

static bool restore_kernel_address_space(uint64_t kernel_address_space,
                                         uint64_t process_address_space) {
    if (!scheduler_activate_current_address_space(kernel_address_space)) {
        console_write_string("OPOS: failed to restore kernel address space\n");
        __asm__ volatile ("cli");
        for (;;) {
            __asm__ volatile ("hlt");
        }
    }
    return paging_address_space_destroy(process_address_space);
}

/* A zeroed page for an mmap directory or chunk, or 0. */
static uint64_t user_mmap_zeroed_page(void) {
    uint64_t physical = physical_page_alloc();
    uint8_t *bytes = physical == 0 ? NULL : physical_page_to_hhdm(physical);
    if (bytes == NULL) {
        if (physical != 0) {
            (void)physical_page_free(physical);
        }
        return 0;
    }
    for (size_t i = 0; i < PAGE_SIZE; i++) {
        bytes[i] = 0;
    }
    return physical;
}

/*
 * The directory slot that holds chunk CHUNK's page address, or NULL when
 * a directory on the way is missing and CREATE is false (or memory ran
 * out). The root and two more levels each index 512 entries.
 */
static uint64_t *user_mmap_slot(struct user_process *process, size_t chunk,
                                bool create) {
    uint64_t *slot = &process->mmap_root;
    for (unsigned level = 3; level > 0; level--) {
        if (*slot == 0) {
            if (!create || (*slot = user_mmap_zeroed_page()) == 0) {
                return NULL;
            }
        }
        uint64_t *table = physical_page_to_hhdm(*slot);
        slot = &table[(chunk >> ((level - 1) * USER_MMAP_DIRECTORY_BITS))
                      & (USER_MMAP_DIRECTORY_ENTRIES - 1)];
    }
    return slot;
}

/* The entries of mmap chunk CHUNK, or NULL when it has none yet. */
static struct user_mmap_entry *user_mmap_chunk(const struct user_process *process,
                                               size_t chunk) {
    if (chunk >= USER_MMAP_CHUNKS) {
        return NULL;
    }
    /* Without CREATE nothing is changed. */
    const uint64_t *slot = user_mmap_slot((struct user_process *)process,
                                          chunk, false);
    return slot == NULL || *slot == 0
        ? NULL : (struct user_mmap_entry *)physical_page_to_hhdm(*slot);
}

/* The first chunk at or after CHUNK that has a page, or USER_MMAP_CHUNKS.
   Missing directories are skipped whole. */
static size_t user_mmap_next_chunk(const struct user_process *process,
                                   size_t chunk) {
    while (chunk < USER_MMAP_CHUNKS) {
        uint64_t physical = process->mmap_root;
        unsigned level = 3;
        while (level > 0 && physical != 0) {
            level--;
            const uint64_t *table = physical_page_to_hhdm(physical);
            physical = table[(chunk >> (level * USER_MMAP_DIRECTORY_BITS))
                             & (USER_MMAP_DIRECTORY_ENTRIES - 1)];
        }
        if (physical != 0) {
            return chunk;
        }
        size_t span = (size_t)1 << (level * USER_MMAP_DIRECTORY_BITS);
        chunk = (chunk / span + 1) * span;
    }
    return USER_MMAP_CHUNKS;
}

static uint64_t user_mmap_page(const struct user_process *process, size_t index) {
    const struct user_mmap_entry *chunk =
        user_mmap_chunk(process, index / USER_MMAP_CHUNK_PAGES);
    return chunk == NULL ? 0 : chunk[index % USER_MMAP_CHUNK_PAGES].page;
}

/* The flags as stored, shared-page bits included. */
static uint64_t user_mmap_raw_flags(const struct user_process *process,
                                    size_t index) {
    const struct user_mmap_entry *chunk =
        user_mmap_chunk(process, index / USER_MMAP_CHUNK_PAGES);
    return chunk == NULL ? 0 : chunk[index % USER_MMAP_CHUNK_PAGES].flags;
}

static uint64_t user_mmap_flags(const struct user_process *process, size_t index) {
    return user_mmap_raw_flags(process, index) & ~USER_MMAP_SHARE_BITS;
}

/* What the page tables get for stored flags: copy-on-write pages stay
   read-only. */
static uint64_t user_mmap_paging_flags(uint64_t raw_flags) {
    uint64_t flags = raw_flags & ~USER_MMAP_SHARE_BITS;
    if ((raw_flags & USER_MMAP_COPY_ON_WRITE) != 0) {
        flags &= ~(uint64_t)PAGING_WRITABLE;
    }
    return flags;
}

/* Whether the page is mapped or reserved (with or without memory). */
static bool user_mmap_used(const struct user_process *process, size_t index) {
    const struct user_mmap_entry *chunk =
        user_mmap_chunk(process, index / USER_MMAP_CHUNK_PAGES);
    return chunk != NULL && (chunk[index % USER_MMAP_CHUNK_PAGES].page != 0
                             || chunk[index % USER_MMAP_CHUNK_PAGES].flags != 0);
}

/* The mmap index of ADDRESS, or 0 below the mmap area. */
static size_t user_mmap_index(uintptr_t address) {
    return address <= USER_MMAP_BASE ? 0
        : (size_t)((address - USER_MMAP_BASE) / PAGE_SIZE);
}

/*
 * The program's image segments, heap (up to its largest size) and stack
 * lie in the mmap area's address range but are not mmap pages. Returns
 * the first index of the first such range that ends after INDEX (and its
 * end in *END), or USER_MMAP_MAX_PAGES.
 */
static size_t user_mmap_blocked(const struct user_process *process,
                                size_t index, size_t *end) {
    size_t best = USER_MMAP_MAX_PAGES;
    size_t best_end = USER_MMAP_MAX_PAGES;
    size_t ranges = process->image_segment_count + 2;
    for (size_t r = 0; r < ranges; r++) {
        uintptr_t low;
        uintptr_t high;
        if (r < process->image_segment_count) {
            low = process->image_segments[r].base;
            high = low + process->image_segments[r].page_count * PAGE_SIZE;
        } else if (r == process->image_segment_count) {
            low = process->heap_base;
            high = low == 0 ? 0 : low + USER_HEAP_MAX_PAGES * PAGE_SIZE;
        } else {
            low = USER_STACK_BASE;
            high = USER_STACK_TOP;
        }
        size_t first = user_mmap_index(low & ~(uintptr_t)(PAGE_SIZE - 1));
        size_t last = user_mmap_index(high + PAGE_SIZE - 1);
        if (high <= low || last <= index) {
            continue;
        }
        if (first < best) {
            best = first;
            best_end = last;
        }
    }
    *end = best_end;
    return best;
}

/* Whether any page of [first, first + count) is blocked (see above). */
static bool user_mmap_range_blocked(const struct user_process *process,
                                    size_t first, size_t count) {
    size_t end;
    return user_mmap_blocked(process, first, &end) < first + count;
}

/*
 * Gives every page in [first, first + count) a chunk, so user_mmap_set
 * cannot fail there. False when out of memory; chunks it added stay and
 * are freed by user_mmap_trim.
 */
static bool user_mmap_prepare(struct user_process *process, size_t first,
                              size_t count) {
    if (count == 0) {
        return true;
    }
    for (size_t chunk = first / USER_MMAP_CHUNK_PAGES;
         chunk <= (first + count - 1) / USER_MMAP_CHUNK_PAGES; chunk++) {
        uint64_t *slot = user_mmap_slot(process, chunk, true);
        if (slot == NULL) {
            return false;
        }
        if (*slot == 0 && (*slot = user_mmap_zeroed_page()) == 0) {
            return false;
        }
    }
    return true;
}

/* Sets an entry whose chunk exists (user_mmap_prepare), or clears one. */
static void user_mmap_set(struct user_process *process, size_t index,
                          uint64_t page, uint64_t flags) {
    struct user_mmap_entry *chunk =
        user_mmap_chunk(process, index / USER_MMAP_CHUNK_PAGES);
    if (chunk != NULL) {
        chunk[index % USER_MMAP_CHUNK_PAGES] =
            (struct user_mmap_entry) { .page = page, .flags = flags };
    }
}

/* Frees the chunks in [first, first + count) that hold no pages. Their
   directories stay until the process ends. */
static void user_mmap_trim(struct user_process *process, size_t first,
                           size_t count) {
    if (count == 0) {
        return;
    }
    size_t last = (first + count - 1) / USER_MMAP_CHUNK_PAGES;
    for (size_t chunk = user_mmap_next_chunk(process,
                                             first / USER_MMAP_CHUNK_PAGES);
         chunk <= last && chunk < USER_MMAP_CHUNKS;
         chunk = user_mmap_next_chunk(process, chunk + 1)) {
        const struct user_mmap_entry *entries = user_mmap_chunk(process, chunk);
        bool empty = true;
        for (size_t i = 0; empty && i < USER_MMAP_CHUNK_PAGES; i++) {
            empty = entries[i].page == 0 && entries[i].flags == 0;
        }
        uint64_t *slot = user_mmap_slot(process, chunk, false);
        if (empty && physical_page_free(*slot)) {
            *slot = 0;
        }
    }
}

/* Frees the directory pages below PHYSICAL (a table LEVELS above the
   chunks) and PHYSICAL itself; the chunk pages must be gone already. */
static bool user_mmap_free_tables(uint64_t physical, unsigned levels) {
    bool freed = true;
    if (levels > 1) {
        const uint64_t *table = physical_page_to_hhdm(physical);
        for (size_t i = 0; i < USER_MMAP_DIRECTORY_ENTRIES; i++) {
            if (table[i] != 0 && !user_mmap_free_tables(table[i], levels - 1)) {
                freed = false;
            }
        }
    }
    return physical_page_free(physical) && freed;
}

/*
 * The first index of COUNT free, unblocked pages in a row within
 * [low, high), or USER_MMAP_MAX_PAGES. Chunks not allocated yet are free
 * throughout.
 */
static size_t user_mmap_find_free_in(const struct user_process *process,
                                     size_t count, size_t low, size_t high) {
    size_t run_start = low;
    size_t index = low;
    while (index < high && high - run_start >= count) {
        size_t blocked_end;
        size_t blocked = user_mmap_blocked(process, index, &blocked_end);
        if (blocked <= index) {
            index = blocked_end;
            run_start = index;
            continue;
        }
        size_t chunk = index / USER_MMAP_CHUNK_PAGES;
        const struct user_mmap_entry *entries = user_mmap_chunk(process, chunk);
        size_t stop;
        if (entries == NULL) {
            size_t next = user_mmap_next_chunk(process, chunk + 1);
            stop = next >= USER_MMAP_CHUNKS ? USER_MMAP_MAX_PAGES
                                            : next * USER_MMAP_CHUNK_PAGES;
        } else if (entries[index % USER_MMAP_CHUNK_PAGES].page != 0
                   || entries[index % USER_MMAP_CHUNK_PAGES].flags != 0) {
            index++;
            run_start = index;
            continue;
        } else {
            stop = index + 1;
        }
        if (stop > blocked) {
            stop = blocked;
        }
        if (stop > high) {
            stop = high;
        }
        if (stop - run_start >= count) {
            return run_start;
        }
        index = stop;
    }
    return USER_MMAP_MAX_PAGES;
}

/*
 * Where a mapping without an address goes: from USER_MMAP_DEFAULT up,
 * then above 4 GiB, and only then in the low 4 GiB, which programs like
 * Wine use for themselves. USER_MMAP_MAX_PAGES when nothing fits.
 */
static size_t user_mmap_find_free(const struct user_process *process,
                                  size_t count) {
    size_t found = user_mmap_find_free_in(process, count,
                                          user_mmap_index(USER_MMAP_DEFAULT),
                                          USER_MMAP_MAX_PAGES);
    if (found == USER_MMAP_MAX_PAGES) {
        found = user_mmap_find_free_in(process, count, USER_4GIB_PAGE,
                                       user_mmap_index(USER_MMAP_DEFAULT));
    }
    if (found == USER_MMAP_MAX_PAGES) {
        found = user_mmap_find_free_in(process, count, 0, USER_4GIB_PAGE);
    }
    return found;
}

/* An interpreter (ld-musl) is loaded into the mmap area: chunks first. */
static bool user_mmap_prepare_interpreter(struct user_process *process,
                                          const struct elf_load_plan *plan) {
    for (size_t i = 0; i < plan->segment_count; i++) {
        const struct elf_load_segment *segment = &plan->segments[i];
        if (!user_mmap_prepare(process,
                               (segment->mapping_base - USER_MMAP_BASE) / PAGE_SIZE,
                               segment->page_count)) {
            return false;
        }
    }
    return true;
}

/* Then its pages, once it is mapped. */
static void user_mmap_record_interpreter(struct user_process *process,
                                         const struct elf_load_plan *plan,
                                         const uint64_t physical[]) {
    for (size_t i = 0; i < plan->segment_count; i++) {
        const struct elf_load_segment *segment = &plan->segments[i];
        size_t mmap_index = (segment->mapping_base - USER_MMAP_BASE) / PAGE_SIZE;
        for (size_t page = 0; page < segment->page_count; page++) {
            user_mmap_set(process, mmap_index + page,
                          physical[segment->page_index + page],
                          user_segment_paging_flags(segment->flags));
        }
    }
}

/*
 * MAP_SHARED pages. Every mapping of one page of the same open file (the
 * same descriptor, a dup, a fork, or one passed with SCM_RIGHTS), or of
 * one shared anonymous mapping across fork, uses the same physical page.
 * A share holds a reference to its open file until its last page goes.
 * A page that was ever mapped writable is written back to the file (up
 * to the file's size) on msync and when its last mapping goes.
 * shortcut: separate open() calls of one file do not share pages, and
 * read()/write() see mapped changes only once written back; a page cache
 * in the VFS would fix both when a program needs that.
 */
#define USER_SHARES 64
#define USER_SHARED_PAGES 16384
#define USER_SHARED_HASH 32768

struct user_share {
    bool used;
    bool has_file;
    uint16_t file_slot;
    uint64_t pages;
};

struct user_shared_page {
    uint64_t physical;
    uint64_t file_page;
    uint32_t users;
    uint8_t share;
    bool written;
};

static struct user_share user_shares[USER_SHARES];
static struct user_shared_page user_shared_pages[USER_SHARED_PAGES];
static uint16_t user_shared_hash[USER_SHARED_HASH]; /* entry + 1; 0 empty */
static size_t user_shared_next_free;

static void user_release_file_slot(uint16_t slot);

static size_t user_shared_bucket(uint8_t share, uint64_t file_page) {
    uint64_t key = (file_page + 1) * 0x9e3779b97f4a7c15ULL
        ^ ((uint64_t)share + 1) * 0xc2b2ae3d27d4eb4fULL;
    return (size_t)(key >> 33) & (USER_SHARED_HASH - 1);
}

/* The entry for file_page of share, or USER_SHARED_PAGES. */
static size_t user_shared_find(uint8_t share, uint64_t file_page) {
    for (size_t slot = user_shared_bucket(share, file_page);
         user_shared_hash[slot] != 0;
         slot = (slot + 1) & (USER_SHARED_HASH - 1)) {
        size_t entry = user_shared_hash[slot] - 1u;
        if (user_shared_pages[entry].share == share
            && user_shared_pages[entry].file_page == file_page) {
            return entry;
        }
    }
    return USER_SHARED_PAGES;
}

static void user_shared_unhash(size_t entry) {
    const struct user_shared_page *page = &user_shared_pages[entry];
    size_t hole = user_shared_bucket(page->share, page->file_page);
    while (user_shared_hash[hole] != entry + 1) {
        hole = (hole + 1) & (USER_SHARED_HASH - 1);
    }
    /* Backward-shift deletion keeps every probe chain unbroken. */
    for (size_t next = (hole + 1) & (USER_SHARED_HASH - 1);
         user_shared_hash[next] != 0;
         next = (next + 1) & (USER_SHARED_HASH - 1)) {
        const struct user_shared_page *moved =
            &user_shared_pages[user_shared_hash[next] - 1u];
        size_t home = user_shared_bucket(moved->share, moved->file_page);
        bool stays = hole < next ? home > hole && home <= next
                                 : home > hole || home <= next;
        if (!stays) {
            user_shared_hash[hole] = user_shared_hash[next];
            hole = next;
        }
    }
    user_shared_hash[hole] = 0;
}

static void user_shared_write_back(const struct user_shared_page *page) {
    const struct user_share *share = &user_shares[page->share];
    if (!page->written || !share->has_file) {
        return;
    }
    struct user_file_descriptor *file = &open_files[share->file_slot];
    struct vfs_metadata metadata;
    uint8_t *data = physical_page_to_hhdm(page->physical);
    uint64_t offset = page->file_page * PAGE_SIZE;
    if (!file->used || data == NULL
        || !vfs_object_metadata(file->object, &metadata)
        || offset >= metadata.size) {
        return;
    }
    size_t bytes = metadata.size - offset < PAGE_SIZE
        ? (size_t)(metadata.size - offset) : PAGE_SIZE;
    size_t written = 0;
    (void)vfs_object_write_at(file->object, (size_t)offset, data, bytes,
                              &written);
}

/* Ends a share that has no pages left. */
static void user_share_drop_if_empty(uint8_t share) {
    struct user_share *entry = &user_shares[share];
    if (!entry->used || entry->pages != 0) {
        return;
    }
    bool has_file = entry->has_file;
    uint16_t slot = entry->file_slot;
    *entry = (struct user_share){0};
    if (has_file) {
        open_files[slot].share = 0;
        user_release_file_slot(slot);
    }
}

/* Drops one mapping of a shared page; the last one frees it. */
static bool user_shared_put(size_t entry) {
    struct user_shared_page *page = &user_shared_pages[entry];
    if (entry >= USER_SHARED_PAGES || page->users == 0) {
        return false;
    }
    if (--page->users != 0) {
        return true;
    }
    user_shared_write_back(page);
    user_shared_unhash(entry);
    uint8_t share = page->share;
    bool freed = physical_page_free(page->physical);
    *page = (struct user_shared_page){0};
    user_shares[share].pages--;
    user_share_drop_if_empty(share);
    return freed;
}

/* The share for MAP_SHARED of file (NULL: a new anonymous one), or
   USER_SHARES when none is free. */
static size_t user_share_for(struct user_file_descriptor *file) {
    if (file != NULL && file->share != 0) {
        return file->share - 1u;
    }
    for (size_t i = 0; i < USER_SHARES; i++) {
        if (!user_shares[i].used) {
            user_shares[i] = (struct user_share){
                .used = true,
                .has_file = file != NULL,
                .file_slot = file != NULL ? (uint16_t)(file - open_files) : 0,
            };
            if (file != NULL) {
                file->references++;
                file->share = (uint8_t)(i + 1);
            }
            return i;
        }
    }
    return USER_SHARES;
}

/* The page for file_page of share with one more mapping (a new one is
   zeroed and filled from the file); its entry goes to *entry. 0 when
   memory or the table is full. */
static uint64_t user_shared_get(uint8_t share, uint64_t file_page,
                                bool writable, size_t *entry) {
    size_t found = user_shared_find(share, file_page);
    if (found == USER_SHARED_PAGES) {
        for (size_t i = 0; i < USER_SHARED_PAGES; i++) {
            size_t at = (user_shared_next_free + i) % USER_SHARED_PAGES;
            if (user_shared_pages[at].users == 0) {
                found = at;
                break;
            }
        }
        if (found == USER_SHARED_PAGES) {
            return 0;
        }
        uint64_t physical = user_mmap_zeroed_page();
        if (physical == 0) {
            return 0;
        }
        const struct user_share *owner = &user_shares[share];
        const struct user_file_descriptor *file =
            owner->has_file ? &open_files[owner->file_slot] : NULL;
        struct vfs_metadata metadata;
        uint64_t offset = file_page * PAGE_SIZE;
        if (file != NULL && vfs_object_metadata(file->object, &metadata)
            && offset < metadata.size) {
            size_t bytes = metadata.size - offset < PAGE_SIZE
                ? (size_t)(metadata.size - offset) : PAGE_SIZE;
            size_t read = 0;
            if (!vfs_object_read_at(file->object, (size_t)offset,
                                    physical_page_to_hhdm(physical), bytes,
                                    &read)) {
                (void)physical_page_free(physical);
                return 0;
            }
        }
        user_shared_pages[found] = (struct user_shared_page){
            .physical = physical,
            .file_page = file_page,
            .share = share,
        };
        size_t slot = user_shared_bucket(share, file_page);
        while (user_shared_hash[slot] != 0) {
            slot = (slot + 1) & (USER_SHARED_HASH - 1);
        }
        user_shared_hash[slot] = (uint16_t)(found + 1);
        user_shares[share].pages++;
        user_shared_next_free = (found + 1) % USER_SHARED_PAGES;
    }
    user_shared_pages[found].users++;
    user_shared_pages[found].written |= writable;
    *entry = found;
    return user_shared_pages[found].physical;
}

/* Frees one mmap page: a shared one through its count. */
static bool user_mmap_free_page(uint64_t physical, uint64_t raw_flags) {
    if ((raw_flags & USER_MMAP_SHARED_PAGE) != 0) {
        return user_shared_put(USER_MMAP_SHARE_ENTRY(raw_flags));
    }
    return physical_page_free(physical);
}

bool user_copy_on_write(uintptr_t address) {
    struct user_process *process = scheduler_current_context();
    if (process == NULL || address < USER_MMAP_BASE
        || address >= USER_MMAP_BASE + USER_MMAP_MAX_PAGES * PAGE_SIZE) {
        return false;
    }
    size_t index = (address - USER_MMAP_BASE) / PAGE_SIZE;
    uint64_t raw = user_mmap_raw_flags(process, index);
    uint64_t flags = raw & ~USER_MMAP_SHARE_BITS;
    uint64_t old_page = user_mmap_page(process, index);
    if ((raw & USER_MMAP_COPY_ON_WRITE) == 0 || old_page == 0
        || flags == USER_MMAP_RESERVED || (flags & PAGING_WRITABLE) == 0) {
        return false;
    }
    uint64_t new_page = physical_page_alloc();
    uint8_t *to = new_page == 0 ? NULL : physical_page_to_hhdm(new_page);
    const uint8_t *from = physical_page_to_hhdm(old_page);
    if (to == NULL || from == NULL) {
        if (new_page != 0) {
            (void)physical_page_free(new_page);
        }
        return false;
    }
    for (size_t i = 0; i < PAGE_SIZE; i++) {
        to[i] = from[i];
    }
    uintptr_t page_address = USER_MMAP_BASE + index * PAGE_SIZE;
    if (!paging_unmap_page(page_address, NULL)
        || !paging_map_page(page_address, new_page, flags)) {
        (void)physical_page_free(new_page);
        return false;
    }
    user_mmap_set(process, index, new_page, flags);
    (void)user_shared_put(USER_MMAP_SHARE_ENTRY(raw));
    return true;
}

static bool release_mmap_pages(struct user_process *process, size_t first_page,
                               size_t page_count) {
    if (process == NULL) {
        return false;
    }
    bool released = true;
    size_t end = first_page + page_count;
    for (size_t i = first_page; i < end; i++) {
        if (user_mmap_chunk(process, i / USER_MMAP_CHUNK_PAGES) == NULL) {
            /* Nothing mapped until the next chunk that has a page. */
            size_t next = user_mmap_next_chunk(process,
                                               i / USER_MMAP_CHUNK_PAGES + 1);
            if (next >= USER_MMAP_CHUNKS) {
                break;
            }
            i = next * USER_MMAP_CHUNK_PAGES - 1;
            continue;
        }
        uint64_t physical_page = user_mmap_page(process, i);
        if (physical_page == 0) {
            /* Reserved without memory, or free. */
            if (user_mmap_flags(process, i) != 0) {
                user_mmap_set(process, i, 0, 0);
            }
            continue;
        }
        uintptr_t virtual_address = USER_MMAP_BASE + i * PAGE_SIZE;
        if (user_mmap_flags(process, i) != USER_MMAP_RESERVED
            && !paging_unmap_page(virtual_address, NULL)) {
            released = false;
            continue;
        }
        if (!user_mmap_free_page(physical_page,
                                 user_mmap_raw_flags(process, i))) {
            released = false;
            continue;
        }
        user_mmap_set(process, i, 0, 0);
    }
    user_mmap_trim(process, first_page, page_count);
    return released;
}

static bool process_mmap_state_clean(const struct user_process *process) {
    if (process == NULL) {
        return false;
    }
    return process->mmap_root == 0;
}

static bool process_resource_state_clean(const struct user_process *process) {
    if (process == NULL || process->state == USER_PROCESS_RUNNING
        || process->address_space != 0 || process->stack_pages[USER_STACK_ARGUMENT_PAGE] != 0
        || process->heap_page_count != 0 || process->image_segment_count != 0
        || process->image_page_count != 0
        || !process_mmap_state_clean(process)) {
        return false;
    }
    for (size_t i = 0; i < ELF_MAX_SEGMENT_PAGES; i++) {
        if (process->image_pages[i] != 0) return false;
    }
    for (size_t i = 0; i < USER_DESCRIPTOR_CAPACITY; i++) {
        if (process->descriptors[i].used) {
            return false;
        }
    }
    return true;
}

bool user_set_elf_image(const uint8_t *image, size_t image_size) {
    if (image == NULL || image_size == 0 || user_elf_image != NULL
        || scheduler_current_context() != NULL) {
        return false;
    }

    user_elf_image = image;
    user_elf_image_size = image_size;
    return true;
}

bool user_exception_dispatch(uint64_t vector, void *saved_frame) {
    struct exception_frame *frame = saved_frame;
    struct user_process *process = scheduler_current_context();
    if (process == NULL || vector > 31 || frame == NULL
        || (frame->code_segment & 3) != 3) {
        return false;
    }

    process->fault_status = 128 + vector;
    process->faulted = true;
    frame->instruction_pointer = (uintptr_t)user_exit_trampoline;
    frame->code_segment = KERNEL_CODE_SELECTOR;
    frame->flags = 0x202;
    frame->stack_pointer = (uintptr_t)(frame + 1);
    frame->stack_segment = KERNEL_DATA_SELECTOR;
    return true;
}

/*
 * set_thread_area (243) and get_thread_area (244) of the 32-bit Linux
 * ABI, through int $0x80 (the OPOS calls there are 1-5). A struct
 * user_desc sets one of the GDT entries 12-14 for this thread; entry -1
 * takes a free one and reports it. Only 32-bit data segments, as on
 * Linux. Wine makes its 32-bit FS selector this way; without it, it
 * reloaded a bad selector after every system call and faulted.
 */
static int64_t user_linux_thread_area(bool set, uintptr_t address) {
    if (!paging_user_range_valid(address, 16, set, false)) {
        return -14;
    }
    uint32_t *info = (uint32_t *)address;
    uint64_t tls[INTERRUPTS_TLS_ENTRIES];
    scheduler_user_tls(tls);
    uint32_t entry = info[0];
    if (!set) {
        if (entry < INTERRUPTS_TLS_FIRST
            || entry >= INTERRUPTS_TLS_FIRST + INTERRUPTS_TLS_ENTRIES) {
            return -22;
        }
        uint64_t d = tls[entry - INTERRUPTS_TLS_FIRST];
        uint32_t type = (uint32_t)(d >> 40) & 0xf;
        info[1] = (uint32_t)((d >> 16) & 0xffffff) | (uint32_t)(d >> 56) << 24;
        info[2] = (uint32_t)(d & 0xffff) | (uint32_t)((d >> 48) & 0xf) << 16;
        info[3] = (uint32_t)((d >> 54) & 1)              /* seg_32bit */
            | ((type >> 2) & 3) << 1                      /* contents */
            | (((type >> 1) & 1) ^ 1) << 3                /* read_exec_only */
            | (uint32_t)((d >> 55) & 1) << 4              /* limit_in_pages */
            | (uint32_t)(((d >> 47) & 1) ^ 1) << 5        /* seg_not_present */
            | (uint32_t)((d >> 52) & 1) << 6;             /* useable */
        if (d == 0) {
            info[3] = 1u << 3 | 1u << 5;
        }
        return 0;
    }
    if (entry == UINT32_MAX) {
        entry = 0;
        while (entry < INTERRUPTS_TLS_ENTRIES && tls[entry] != 0) {
            entry++;
        }
        if (entry == INTERRUPTS_TLS_ENTRIES) {
            return -3; /* ESRCH, as on Linux */
        }
        entry += INTERRUPTS_TLS_FIRST;
    } else if (entry < INTERRUPTS_TLS_FIRST
               || entry >= INTERRUPTS_TLS_FIRST + INTERRUPTS_TLS_ENTRIES) {
        return -22;
    }
    uint32_t base = info[1];
    uint32_t limit = info[2];
    uint32_t flags = info[3];
    bool seg_32bit = (flags & 1) != 0;
    uint32_t contents = (flags >> 1) & 3;
    bool read_exec_only = (flags & 8) != 0;
    bool limit_in_pages = (flags & 16) != 0;
    bool not_present = (flags & 32) != 0;
    bool useable = (flags & 64) != 0;
    bool empty = base == 0 && limit == 0 && contents == 0 && read_exec_only
        && !seg_32bit && !limit_in_pages && not_present && !useable;
    uint64_t descriptor = 0;
    if (!empty && !(base == 0 && limit == 0 && flags == 0)) {
        if (!seg_32bit || contents > 1 || (flags & 128) != 0) {
            return -22;
        }
        uint64_t type = (uint64_t)(read_exec_only ? 0 : 2) | contents << 2 | 1;
        descriptor = (limit & 0xffffULL)
            | (uint64_t)(base & 0xffffff) << 16
            | type << 40
            | 1ULL << 44                      /* code or data */
            | 3ULL << 45                      /* DPL 3 */
            | (uint64_t)(not_present ? 0 : 1) << 47
            | (uint64_t)((limit >> 16) & 0xf) << 48
            | (uint64_t)(useable ? 1 : 0) << 52
            | 1ULL << 54                      /* 32-bit */
            | (uint64_t)(limit_in_pages ? 1 : 0) << 55
            | (uint64_t)(base >> 24) << 56;
    }
    tls[entry - INTERRUPTS_TLS_FIRST] = descriptor;
    scheduler_set_user_tls(tls);
    info[0] = entry;
    return 0;
}

void user_syscall_dispatch(void *saved_registers) {
    struct syscall_frame *frame = saved_registers;
    struct user_process *process = scheduler_current_context();
    if (process == NULL || frame == NULL
        || frame->vector != USER_SYSCALL_VECTOR
        || frame->code_segment != 0x43) {
        return;
    }
    if (frame->rax == 243 || frame->rax == 244) {
        frame->rax = (uint64_t)user_linux_thread_area(
            frame->rax == 243, (uintptr_t)(uint32_t)frame->rbx);
        return;
    }

    if (frame->rax == USER_SYSCALL_WRITE) {
        if (frame->rdi != 1) {
            frame->rax = (uint64_t)(int64_t)-9;
            return;
        }
        if (frame->rdx > USER_WRITE_MAX) {
            frame->rax = (uint64_t)(int64_t)-22;
            return;
        }
        if (frame->rdx != 0
            && !paging_user_range_valid((uintptr_t)frame->rsi, (size_t)frame->rdx,
                                        false, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
            return;
        }

        console_write_bytes((const char *)(uintptr_t)frame->rsi, (size_t)frame->rdx);
        frame->rax = frame->rdx;
        return;
    }

    if (frame->rax == USER_SYSCALL_EXIT) {
        frame->rax = frame->rdi;
        frame->instruction_pointer = (uintptr_t)user_exit_trampoline;
        frame->code_segment = KERNEL_CODE_SELECTOR;
        frame->flags = 0x202;
        /* Return through a kernel stack frame before restoring the saved C stack. */
        frame->user_stack = (uintptr_t)(frame + 1);
        frame->stack_segment = KERNEL_DATA_SELECTOR;
        return;
    }

    if (frame->rax == USER_SYSCALL_READ) {
        if (frame->rdi != 0) {
            frame->rax = (uint64_t)(int64_t)-9;
            return;
        }
        if (frame->rdx > USER_READ_MAX) {
            frame->rax = (uint64_t)(int64_t)-22;
            return;
        }
        if (frame->rdx != 0
            && !paging_user_range_valid((uintptr_t)frame->rsi, (size_t)frame->rdx,
                                        true, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
            return;
        }

        char *buffer = (char *)(uintptr_t)frame->rsi;
        size_t length = 0;
        while (length < frame->rdx) {
            char character;
            if (!keyboard_wait_character(&character)) {
                frame->rax = (uint64_t)(int64_t)-5;
                return;
            }

            if (character == '\b') {
                if (length != 0) {
                    length--;
                    user_console_write(1, &character, 1);
                }
                continue;
            }
            if (character != '\n' && (character < ' ' || character > '~')) {
                continue;
            }

            /* Another thread may have unmapped it while we waited. */
            if (!paging_user_range_valid((uintptr_t)(buffer + length), 1,
                                         true, false)) {
                frame->rax = (uint64_t)(int64_t)-14;
                return;
            }
            buffer[length++] = character;
            user_console_write(1, &character, 1);
            if (character == '\n') {
                break;
            }
        }
        frame->rax = length;
        return;
    }

    if (frame->rax == USER_SYSCALL_SPAWN) {
        if (frame->rdi == 1
            && (frame->rdx == 0 || frame->rdx > 255)) {
            frame->rax = (uint64_t)(int64_t)-36;
            return;
        }
        if (frame->rdi == 1
            && !paging_user_range_valid((uintptr_t)frame->rsi,
                                         (size_t)frame->rdx, false, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
            return;
        }
        frame->rax = (uint64_t)user_spawn_child(
            process, frame->rdi, (const char *)(uintptr_t)frame->rsi,
            (size_t)frame->rdx);
        return;
    }

    if (frame->rax == USER_SYSCALL_WAIT) {
        if (frame->rsi != 0
            && !paging_user_range_valid((uintptr_t)frame->rsi,
                                         sizeof(uint64_t), true, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
            return;
        }
        uint64_t child_process_id = 0;
        int64_t status = user_wait_child(process, frame->rdi,
                                         &child_process_id);
        if (status >= 0 && frame->rsi != 0
            && paging_user_range_valid((uintptr_t)frame->rsi,
                                       sizeof(uint64_t), true, false)) {
            *(uint64_t *)(uintptr_t)frame->rsi = child_process_id;
        }
        frame->rax = (uint64_t)status;
        return;
    }

    frame->rax = (uint64_t)(int64_t)-38;
}

struct user_exec_vectors {
    size_t argument_count;
    size_t environment_count;
    size_t string_size;
    uint16_t argument_offsets[USER_EXEC_VECTOR_MAX];
    uint16_t environment_offsets[USER_EXEC_VECTOR_MAX];
    char strings[USER_EXEC_STRING_MAX];
};

_Static_assert(offsetof(struct linux_syscall_frame, rax) == 96,
               "Linux syscall register frame layout");
_Static_assert(offsetof(struct linux_syscall_frame, fs_base) == 120,
               "Linux syscall FS-base frame layout");

struct linux_iovec {
    uintptr_t base;
    uint64_t length;
};

struct linux_timespec {
    int64_t seconds;
    int64_t nanoseconds;
};

struct linux_stat {
    uint64_t device;
    uint64_t inode;
    uint64_t link_count;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t padding;
    uint64_t device_type;
    int64_t size;
    int64_t block_size;
    int64_t block_count;
    struct linux_timespec access_time;
    struct linux_timespec modification_time;
    struct linux_timespec change_time;
    int64_t reserved[3];
};

struct linux_dirent64 {
    uint64_t inode;
    int64_t next_offset;
    uint16_t record_length;
    uint8_t type;
    char name[1];
} __attribute__((packed));

_Static_assert(sizeof(struct linux_stat) == 144, "Linux stat layout");
_Static_assert(offsetof(struct linux_dirent64, name) == 19,
               "Linux dirent64 layout");

struct linux_timeval {
    int64_t seconds;
    int64_t microseconds;
};

struct linux_timezone {
    int32_t minutes_west;
    int32_t dst_time;
};

struct linux_utsname {
    char sysname[LINUX_UTS_FIELD_SIZE];
    char nodename[LINUX_UTS_FIELD_SIZE];
    char release[LINUX_UTS_FIELD_SIZE];
    char version[LINUX_UTS_FIELD_SIZE];
    char machine[LINUX_UTS_FIELD_SIZE];
    char domainname[LINUX_UTS_FIELD_SIZE];
};

_Static_assert(sizeof(struct linux_utsname) == 390, "Linux utsname layout");

static void copy_utsname_field(char destination[LINUX_UTS_FIELD_SIZE],
                               const char *source) {
    size_t i = 0;
    while (i + 1 < LINUX_UTS_FIELD_SIZE && source[i] != '\0') {
        destination[i] = source[i];
        i++;
    }
    destination[i] = '\0';
    for (i++; i < LINUX_UTS_FIELD_SIZE; i++) {
        destination[i] = '\0';
    }
}

/* Console output for fd 1/2; stderr is drawn in the error colour. */
static user_console_sink console_sink;

void user_set_console_sink(user_console_sink sink) {
    console_sink = sink;
}

static user_console_input console_input;
static user_console_pending console_pending;

void user_set_console_input(user_console_input input,
                            user_console_pending pending) {
    console_input = input;
    console_pending = pending;
}

/*
 * The console as a Linux terminal (docs/linux-programs.md, step 5): one
 * set of termios settings shared by every program, as with one tty.
 * Programs change them with TCSETS; the desktop puts the defaults back
 * when a program from the Terminal ends.
 */
#define LINUX_TTY_ICRNL 0x100u
#define LINUX_VINTR 0
#define LINUX_VERASE 2
#define LINUX_VKILL 3
#define LINUX_VEOF 4
#define LINUX_VTIME 5
#define LINUX_VMIN 6
#define LINUX_TERMIOS_SIZE 36 /* the kernel's struct termios */

struct linux_termios {
    uint32_t iflag;
    uint32_t oflag;
    uint32_t cflag;
    uint32_t lflag;
    uint8_t line;
    uint8_t cc[19];
};

static const struct linux_termios user_tty_defaults = {
    .iflag = 0x0500,  /* ICRNL | IXON */
    .oflag = 0x0005,  /* OPOST | ONLCR */
    .cflag = 0x00bf,  /* B38400 | CS8 | CREAD */
    .lflag = 0x8a3b,  /* ISIG ICANON ECHO ECHOE ECHOK ECHOCTL ECHOKE IEXTEN */
    .cc = {3, 0x1c, 127, 21, 4, 0, 1, 0, 17, 19, 26},
};
static struct linux_termios user_tty = user_tty_defaults;
static uint16_t user_tty_rows = 24;
static uint16_t user_tty_columns = 96;

void user_set_console_size(uint16_t rows, uint16_t columns) {
    if (rows != 0 && columns != 0) {
        user_tty_rows = rows;
        user_tty_columns = columns;
    }
}

void user_console_reset(void) {
    user_tty = user_tty_defaults;
}

uint32_t user_console_local_flags(void) {
    return user_tty.lflag;
}

/* One character from the Terminal, or the keyboard without a desktop
   (which can only wait). */
static int user_console_get(char *character, uint64_t deadline) {
    if (console_input != NULL) {
        return console_input(character, deadline);
    }
    if (deadline != UINT64_MAX) {
        return 0;
    }
    return keyboard_wait_character(character) ? 1 : -1;
}

static void user_console_write(uint64_t file_descriptor, const char *data,
                               size_t length);

/*
 * read() on the console. Line mode (ICANON): editing with Backspace and
 * Ctrl+U, Ctrl+D ends input, the read returns at the end of a line.
 * Raw mode: VMIN and VTIME decide how long to wait; each key is returned
 * as typed. ECHO shows what is typed; ISIG makes Ctrl+C a SIGINT.
 */
static int64_t user_console_read(struct user_process *process,
                                 uintptr_t buffer_address, size_t length) {
    const struct linux_termios tty = user_tty;
    bool canonical = (tty.lflag & LINUX_TTY_ICANON) != 0;
    bool echo = (tty.lflag & LINUX_TTY_ECHO) != 0;
    char *buffer = (char *)buffer_address;
    size_t bytes_read = 0;
    size_t minimum = canonical ? 1 : tty.cc[LINUX_VMIN];
    uint64_t deadline = UINT64_MAX;
    if (!canonical && minimum == 0) {
        /* VTIME is in tenths of a second; timer ticks are hundredths. */
        deadline = tty.cc[LINUX_VTIME] == 0
            ? 0 : timer_ticks() + (uint64_t)tty.cc[LINUX_VTIME] * 10;
    }
    while (bytes_read < length) {
        char character;
        int got = user_console_get(&character, deadline);
        if (got < 0) {
            if (bytes_read != 0) {
                break;
            }
            return user_current_signal_pending() ? -4 : -5;
        }
        if (got == 0) {
            break;
        }
        uint8_t byte = (uint8_t)character;
        if (byte == '\r' && (tty.iflag & LINUX_TTY_ICRNL) != 0) {
            byte = '\n';
        }
        if ((tty.lflag & LINUX_TTY_ISIG) != 0 && byte == tty.cc[LINUX_VINTR]
            && byte != 0) {
            (void)user_process_signal(process->id, 2);
            if (echo) {
                user_console_write(1, "^C", 2);
            }
            return -4;
        }
        if (canonical) {
            if (byte == tty.cc[LINUX_VERASE] || byte == '\b') {
                if (bytes_read != 0) {
                    bytes_read--;
                    if (echo) {
                        user_console_write(1, "\b \b", 3);
                    }
                }
                continue;
            }
            if (byte == tty.cc[LINUX_VKILL] && byte != 0) {
                while (bytes_read != 0) {
                    bytes_read--;
                    if (echo) {
                        user_console_write(1, "\b \b", 3);
                    }
                }
                continue;
            }
            if (byte == tty.cc[LINUX_VEOF] && byte != 0) {
                break; /* Ctrl+D: what was typed, or 0 for end of input */
            }
        }
        /* Another thread may have unmapped it while we waited. */
        if (!paging_user_range_valid((uintptr_t)(buffer + bytes_read), 1,
                                     true, false)) {
            return -14;
        }
        buffer[bytes_read++] = (char)byte;
        if (echo && (byte == '\n' || byte == '\t'
                     || (byte >= ' ' && byte < 0x7f) || !canonical)) {
            user_console_write(1, (const char *)&byte, 1);
        }
        if (canonical && byte == '\n') {
            break;
        }
        if (!canonical && bytes_read >= minimum) {
            deadline = 0; /* take what is already typed, then return */
        }
    }
    return (int64_t)bytes_read;
}

static void user_console_write(uint64_t file_descriptor, const char *data,
                               size_t length) {
    if (console_sink != NULL) {
        console_sink(data, length, file_descriptor == 2);
        return;
    }
    if (file_descriptor == 2) {
        console_set_text_style(CONSOLE_TEXT_ERROR);
    }
    console_write_bytes(data, length);
    if (file_descriptor == 2) {
        console_set_text_style(CONSOLE_TEXT_NORMAL);
    }
}

static int64_t user_socket_send(struct user_process *process,
                                uint64_t descriptor, uintptr_t buffer,
                                size_t length, uint64_t flags,
                                const uint8_t *to_ip, uint16_t to_port,
                                bool kernel_buffer);
static int64_t user_socket_receive(struct user_process *process,
                                   uint64_t descriptor, uintptr_t buffer,
                                   size_t length, uint64_t flags,
                                   uint8_t from_ip[4], uint16_t *from_port,
                                   bool kernel_buffer);
static void user_socket_release(struct user_file_descriptor *file);

static int64_t user_copy_file_path(uintptr_t address, char path[],
                                   size_t *path_length) {
    if (address == 0 || path == NULL || path_length == NULL) {
        return -14;
    }
    for (size_t i = 0; i < USER_FILE_PATH_CAPACITY; i++) {
        if (address > UINTPTR_MAX - i
            || !paging_user_range_valid(address + i, 1, false, false)) {
            return -14;
        }
        char character = *(const char *)(address + i);
        if (character == '\0') {
            if (i == 0) {
                return -2;
            }
            *path_length = i;
            return 0;
        }
        path[i] = character;
    }
    return -36;
}

static struct user_file_descriptor *user_file_descriptor(
    struct user_process *process, uint64_t descriptor) {
    if (process == NULL || descriptor >= USER_DESCRIPTOR_CAPACITY) {
        return NULL;
    }
    struct user_descriptor *entry = &process->descriptors[descriptor];
    if (!entry->used || entry->file_slot >= USER_OPEN_FILE_CAPACITY) {
        return NULL;
    }
    struct user_file_descriptor *file = &open_files[entry->file_slot];
    return file->used && file->references != 0 ? file : NULL;
}

/* Descriptors 0-2 before they are redirected or closed: the console. */
static bool user_descriptor_implicit_console(struct user_process *process,
                                             uint64_t descriptor) {
    return process != NULL && descriptor < USER_FIRST_FILE_DESCRIPTOR
        && !process->descriptors[descriptor].used
        && !process->descriptors[descriptor].closed;
}

/* The console (the Terminal): an implicit descriptor, or an open copy of
   it made by dup, fcntl or opening /dev/tty. */
static bool user_descriptor_console(struct user_process *process,
                                    uint64_t descriptor) {
    if (user_descriptor_implicit_console(process, descriptor)) {
        return true;
    }
    const struct user_file_descriptor *file =
        user_file_descriptor(process, descriptor);
    return file != NULL && file->kind == USER_OPEN_FILE_DEVICE
        && file->device == USER_DEVICE_TTY;
}

static struct user_pipe *user_file_pipe(
    const struct user_file_descriptor *file) {
    if (file == NULL
        || (file->kind != USER_OPEN_FILE_PIPE_READ
            && file->kind != USER_OPEN_FILE_PIPE_WRITE)
        || file->pipe_slot >= USER_PIPE_CAPACITY
        || !pipes[file->pipe_slot].used) {
        return NULL;
    }
    return &pipes[file->pipe_slot];
}

static int64_t user_pipe_read(struct user_file_descriptor *file,
                              uint8_t *buffer, size_t length) {
    struct user_pipe *pipe = user_file_pipe(file);
    if (pipe == NULL || file->kind != USER_OPEN_FILE_PIPE_READ) {
        return -9;
    }
    if (length == 0) {
        return 0;
    }
    for (;;) {
        uint64_t flags;
        __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
        if (pipe->size != 0) {
            size_t copied = length < pipe->size ? length : pipe->size;
            /* Checked again here: blocking let other threads run. */
            if (!paging_user_range_valid((uintptr_t)buffer, copied, true,
                                         false)) {
                if ((flags & (1u << 9)) != 0) {
                    __asm__ volatile ("sti" : : : "memory");
                }
                return -14;
            }
            for (size_t i = 0; i < copied; i++) {
                buffer[i] = pipe->data[pipe->read_offset];
                pipe->read_offset =
                    (pipe->read_offset + 1) % USER_PIPE_BUFFER_CAPACITY;
            }
            pipe->size -= copied;
            scheduler_wake_event(pipe);
            user_poll_wake();
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return (int64_t)copied;
        }
        if (pipe->writers == 0) {
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return 0;
        }
        if (file->nonblocking) {
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return -11; /* EAGAIN */
        }
        if (!scheduler_block_current_locked(pipe)) {
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return -5;
        }
        if ((flags & (1u << 9)) != 0) {
            __asm__ volatile ("sti" : : : "memory");
        }
    }
}

/* user_buffer: buffer is user memory (checked again after blocking). */
static int64_t user_pipe_write(struct user_file_descriptor *file,
                               const uint8_t *buffer, size_t length,
                               bool user_buffer) {
    struct user_pipe *pipe = user_file_pipe(file);
    if (pipe == NULL || file->kind != USER_OPEN_FILE_PIPE_WRITE) {
        return -9;
    }
    if (length == 0) {
        return 0;
    }
    for (;;) {
        uint64_t flags;
        __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
        if (pipe->readers == 0) {
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return -32;
        }
        if (length <= USER_PIPE_BUFFER_CAPACITY - pipe->size) {
            /* Checked again here: blocking let other threads run. */
            if (user_buffer
                && !paging_user_range_valid((uintptr_t)buffer, length, false,
                                            false)) {
                if ((flags & (1u << 9)) != 0) {
                    __asm__ volatile ("sti" : : : "memory");
                }
                return -14;
            }
            for (size_t i = 0; i < length; i++) {
                pipe->data[pipe->write_offset] = buffer[i];
                pipe->write_offset =
                    (pipe->write_offset + 1) % USER_PIPE_BUFFER_CAPACITY;
            }
            pipe->size += length;
            scheduler_wake_event(pipe);
            user_poll_wake();
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return (int64_t)length;
        }
        if (file->nonblocking) {
            /* All or nothing, like Linux for writes up to PIPE_BUF. */
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return -11; /* EAGAIN */
        }
        if (!scheduler_block_current_locked(pipe)) {
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return -5;
        }
        if ((flags & (1u << 9)) != 0) {
            __asm__ volatile ("sti" : : : "memory");
        }
    }
}

static bool user_close_open_file(struct user_file_descriptor *file) {
    if (file == NULL || !file->used) {
        return false;
    }
    if (file->kind == USER_OPEN_FILE_VFS) {
        return vfs_close_object(file->object);
    }
    if (file->kind == USER_OPEN_FILE_DEVICE) {
        return true;
    }
    if (file->kind == USER_OPEN_FILE_SOCKET) {
        user_socket_release(file);
        return true;
    }
    struct user_pipe *pipe = user_file_pipe(file);
    if (pipe == NULL) {
        return false;
    }
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    if (file->kind == USER_OPEN_FILE_PIPE_READ) {
        if (pipe->readers == 0) {
            if ((flags & (1u << 9)) != 0) __asm__ volatile ("sti");
            return false;
        }
        pipe->readers--;
    } else {
        if (pipe->writers == 0) {
            if ((flags & (1u << 9)) != 0) __asm__ volatile ("sti");
            return false;
        }
        pipe->writers--;
    }
    scheduler_wake_event(pipe);
    user_poll_wake();
    if (pipe->readers == 0 && pipe->writers == 0) {
        *pipe = (struct user_pipe){0};
    }
    if ((flags & (1u << 9)) != 0) {
        __asm__ volatile ("sti" : : : "memory");
    }
    return true;
}

static bool user_path_component_equal(const char *component, size_t length,
                                      const char *expected) {
    size_t i = 0;
    while (expected[i] != '\0') {
        if (i == length || component[i] != expected[i]) {
            return false;
        }
        i++;
    }
    return i == length;
}

static bool user_path_append_component(char path[], size_t *path_length,
                                       const char *component,
                                       size_t component_length) {
    size_t separator = *path_length > 1 ? 1 : 0;
    if (*path_length + separator + component_length
        >= USER_FILE_PATH_CAPACITY) {
        return false;
    }
    if (separator != 0) {
        path[(*path_length)++] = '/';
    }
    for (size_t i = 0; i < component_length; i++) {
        path[(*path_length)++] = component[i];
    }
    return true;
}

static void user_path_remove_component(char path[], size_t *path_length) {
    while (*path_length > 1 && path[*path_length - 1] != '/') {
        (*path_length)--;
    }
    if (*path_length > 1) {
        (*path_length)--;
    }
}

static void user_rewrite_path(char path[], size_t *path_length,
                              const char *old_path, size_t old_length,
                              const char *new_path, size_t new_length);
static bool user_path_prefix_equal(const char *path, size_t path_length,
                                   const char *prefix,
                                   size_t prefix_length);

/*
 * A program's path as an OPOS path: relative to the working folder or a
 * directory descriptor, "." and ".." removed, /tmp mapped, and symlinks
 * followed (the last component's only when follow_last: lstat, readlink,
 * unlink, rename and the like act on the link itself). Callers check
 * permissions on the result, so a link cannot reach further than its
 * target's own path could.
 */
static int64_t user_resolve_path(struct user_process *process,
                                 int64_t directory_descriptor,
                                 uintptr_t path_address, char path[],
                                 size_t *path_length, bool follow_last) {
    if (process == NULL || path == NULL || path_length == NULL) {
        return -22;
    }
    char input[USER_FILE_PATH_CAPACITY];
    size_t input_length;
    int64_t copied = user_copy_file_path(path_address, input, &input_length);
    if (copied != 0) {
        return copied;
    }

    size_t output_length;
    if (input[0] == '/') {
        path[0] = '/';
        output_length = 1;
    } else {
        const char *base;
        size_t base_length;
        if (directory_descriptor == LINUX_AT_FDCWD) {
            base = process->cwd;
            base_length = process->cwd_length;
        } else {
            struct user_file_descriptor *directory = user_file_descriptor(
                process, (uint64_t)directory_descriptor);
            if (directory == NULL) {
                return -9;
            }
            if (!directory->directory) {
                return -20;
            }
            if (!vfs_object_namespace_path(directory->object, path,
                                           USER_FILE_PATH_CAPACITY,
                                           &output_length)) {
                return -2;
            }
            base = path;
            base_length = output_length;
        }
        output_length = base_length;
        if (base != path) {
            for (size_t i = 0; i < base_length; i++) {
                path[i] = base[i];
            }
        }
    }

    size_t start = 0;
    while (start < input_length) {
        while (start < input_length && input[start] == '/') {
            start++;
        }
        size_t end = start;
        while (end < input_length && input[end] != '/') {
            end++;
        }
        size_t component_length = end - start;
        if (component_length != 0
            && !user_path_component_equal(input + start, component_length, ".")) {
            if (user_path_component_equal(input + start, component_length, "..")) {
                user_path_remove_component(path, &output_length);
            } else if (!user_path_append_component(path, &output_length,
                                                   input + start,
                                                   component_length)) {
                return -36;
            }
        }
        start = end + 1;
    }
    if (output_length == 0 || path[0] != '/') {
        return -2;
    }
    /* OPOS has no shared /tmp: a confined program's /tmp is its own
       <home>/tmp, which TMPDIR names too (Wine keeps wineserver's socket
       in /tmp/.wine-<uid> whatever TMPDIR says). */
    const char *own = process->identity.private_path;
    if (process->identity.confined && own[0] != '\0') {
        char tmp[USER_FILE_PATH_CAPACITY];
        size_t tmp_length = 0;
        while (own[tmp_length] != '\0'
               && tmp_length + 5 < sizeof(tmp)) {
            tmp[tmp_length] = own[tmp_length];
            tmp_length++;
        }
        for (size_t i = 0; i < 4; i++) {
            tmp[tmp_length++] = "/tmp"[i];
        }
        user_rewrite_path(path, &output_length, "/tmp", 4, tmp,
                          tmp_length);
    }
    int followed = vfs_follow_links(path, output_length, follow_last, path,
                                    USER_FILE_PATH_CAPACITY, &output_length);
    if (followed != 0) {
        return followed;
    }
    *path_length = output_length;
    return 0;
}

static int64_t user_resolve_file_path(struct user_process *process,
                                      int64_t directory_descriptor,
                                      uintptr_t path_address, char path[],
                                      size_t *path_length) {
    return user_resolve_path(process, directory_descriptor, path_address,
                             path, path_length, true);
}

/* Real-time clock as decimal YYYYMMDDhhmmss, or 0 when unreadable. */
uint64_t user_clock_stamp(void) {
    struct rtc_time time;
    if (!rtc_read(&time)) {
        return 0;
    }
    return ((((uint64_t)time.year * 100 + time.month) * 100 + time.day)
                * 100 + time.hour) * 10000
        + (uint64_t)time.minute * 100 + time.second;
}

/* The program's manifest name with the executable's beside it, as
   prompts and notifications show it: "Name (file)", or just the file
   name when there is no manifest name or it is the same. */
static void user_program_label(const struct user_process *process,
                               char *label, size_t capacity) {
    /* A manifest name is the program's own claim: show the executable's
       name beside it, so "Files" cannot pass for the real Files. */
    const char *claimed = process->identity.program_name;
    size_t same = 0;
    while (claimed[same] != '\0' && process->name[same] != '\0'
           && (claimed[same] | 0x20) == (process->name[same] | 0x20)) {
        same++;
    }
    bool redundant = claimed[same] == '\0' && process->name[same] == '\0';
    size_t used = 0;
    for (size_t i = 0; !redundant && claimed[i] != '\0'
                       && used + 1 < capacity; i++) {
        label[used++] = claimed[i];
    }
    if (used != 0) {
        static const char open[] = " (";
        for (size_t i = 0; open[i] != '\0' && used + 1 < capacity; i++) {
            label[used++] = open[i];
        }
    }
    size_t file_start = used;
    for (size_t i = 0; process->name[i] != '\0' && used + 2 < capacity;
         i++) {
        label[used++] = process->name[i];
    }
    if (file_start != 0) {
        label[used++] = ')';
    }
    label[used] = '\0';
}

/*
 * Asks the person at the desktop whether this program may have
 * capability, at most once per process. Allow and refuse are stored for
 * the program; no desktop, a busy prompt, or ending the program refuses
 * this time only.
 */
static bool user_ask_capability(struct user_process *process,
                                uint32_t capability) {
    process->identity.askable &= ~capability;
    const char *claimed = process->identity.program_name;
    char label[72];
    user_program_label(process, label, sizeof(label));
    int64_t answer = desktop_app_ask_permission(process->id, label,
                                                capability);
    if (answer < 0) {
        return false;
    }
    (void)permission_grants_decide(process->identity.account,
                                   process->identity.program,
                                   claimed[0] != '\0' ? claimed
                                                      : process->name,
                                   capability, answer == 1,
                                   user_clock_stamp());
    if (answer == 1) {
        process->identity.capabilities |= capability;
    }
    return answer == 1;
}

/* True when the process holds capability, after asking the person if the
   program may still ask for it. */
static bool user_capability_allowed(struct user_process *process,
                                    uint32_t capability) {
    if (permission_has(&process->identity, capability)) {
        return true;
    }
    return process->identity.program_known
        && (process->identity.askable & capability) == capability
        && user_ask_capability(process, capability);
}

/* True when the process's identity may access the resolved path. A
   program that may still ask for the missing capability asks first. */
static bool user_path_allowed(struct user_process *process,
                              const char *path, size_t path_length,
                              enum permission_access access) {
    if (permission_program_allows(&process->identity, path, path_length,
                                  access)) {
        return true;
    }
    uint32_t missing = permission_program_missing(&process->identity, path,
                                                  path_length, access);
    return missing != 0 && user_capability_allowed(process, missing)
        && permission_program_allows(&process->identity, path, path_length,
                                     access);
}

/*
 * Linux identity (docs/linux-programs.md): each account is one non-root
 * user, uid and gid 1000 + its account index. Processes without an
 * account (the kernel shell's) are root, uid 0.
 */
static uint32_t user_linux_uid(const struct user_process *process) {
    size_t account = process->identity.account;
    if (account == PERMISSION_NO_ACCOUNT || account >= accounts_count()) {
        return 0;
    }
    return 1000 + (uint32_t)account;
}

static const char *user_identity_name(
    const struct permission_identity *identity) {
    size_t account = identity->account;
    if (account == PERMISSION_NO_ACCOUNT || account >= accounts_count()) {
        return NULL;
    }
    return accounts_name(account);
}

/* HOME for a program: its storage folder when confined (each missing
   level is made when create is set), else the account's home, else /. */
static void user_identity_home(const struct permission_identity *identity,
                               char *home, size_t capacity, bool create) {
    const char *name = user_identity_name(identity);
    size_t used = 0;
    if (identity->confined && identity->private_path[0] != '\0') {
        while (identity->private_path[used] != '\0'
               && used + 1 < capacity) {
            home[used] = identity->private_path[used];
            used++;
        }
        home[used] = '\0';
        /* <home>/AppData/Programs/<folder>: make each missing level. */
        for (size_t i = 1; create && i <= used; i++) {
            if (i == used || home[i] == '/') {
                (void)vfs_create_directory(home, i);
            }
        }
        return;
    }
    if (name != NULL) {
        static const char root[] = ACCOUNT_HOME_ROOT "/";
        for (size_t i = 0; root[i] != '\0' && used + 1 < capacity; i++) {
            home[used++] = root[i];
        }
        for (size_t i = 0; name[i] != '\0' && used + 1 < capacity; i++) {
            home[used++] = name[i];
        }
        home[used] = '\0';
        return;
    }
    home[0] = '/';
    home[1] = '\0';
}

static enum user_device user_device_for_path(const char *path,
                                             size_t length) {
    static const struct {
        const char *path;
        enum user_device device;
    } devices[] = {
        {"/dev/null", USER_DEVICE_NULL},
        {"/dev/zero", USER_DEVICE_ZERO},
        {"/dev/full", USER_DEVICE_FULL},
        {"/dev/random", USER_DEVICE_RANDOM},
        {"/dev/urandom", USER_DEVICE_URANDOM},
        {"/dev/tty", USER_DEVICE_TTY},
        {"/etc/passwd", USER_DEVICE_PASSWD},
        {"/etc/group", USER_DEVICE_GROUP},
    };
    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++) {
        size_t j = 0;
        while (j < length && devices[i].path[j] != '\0'
               && devices[i].path[j] == path[j]) {
            j++;
        }
        if (j == length && devices[i].path[j] == '\0') {
            return devices[i].device;
        }
    }
    return USER_DEVICE_NONE;
}

static bool user_device_generated(enum user_device device) {
    return device == USER_DEVICE_PASSWD || device == USER_DEVICE_GROUP;
}

static size_t user_append_text(char *buffer, size_t used, size_t capacity,
                               const char *text) {
    for (size_t i = 0; text[i] != '\0' && used + 1 < capacity; i++) {
        buffer[used++] = text[i];
    }
    buffer[used] = '\0';
    return used;
}

static size_t user_append_decimal(char *buffer, size_t used,
                                  size_t capacity, uint32_t value) {
    char digits[11];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (count > 0 && used + 1 < capacity) {
        buffer[used++] = digits[--count];
    }
    buffer[used] = '\0';
    return used;
}

/* /etc/passwd or /etc/group as this process sees them: root and its own
   account, whose home is the program's HOME. */
#define USER_GENERATED_CAPACITY 512
static size_t user_device_text(struct user_process *process,
                               enum user_device device,
                               char text[USER_GENERATED_CAPACITY]) {
    const char *name = user_identity_name(&process->identity);
    uint32_t uid = user_linux_uid(process);
    size_t used = 0;
    text[0] = '\0';
    if (device == USER_DEVICE_PASSWD) {
        used = user_append_text(text, used, USER_GENERATED_CAPACITY,
                                "root:x:0:0:root:/:/bin/sh\n");
    } else {
        used = user_append_text(text, used, USER_GENERATED_CAPACITY,
                                "root:x:0:\n");
    }
    if (name == NULL || uid == 0) {
        return used;
    }
    used = user_append_text(text, used, USER_GENERATED_CAPACITY, name);
    used = user_append_text(text, used, USER_GENERATED_CAPACITY, ":x:");
    used = user_append_decimal(text, used, USER_GENERATED_CAPACITY, uid);
    if (device == USER_DEVICE_PASSWD) {
        char home[USER_FILE_PATH_CAPACITY];
        user_identity_home(&process->identity, home, sizeof(home), false);
        used = user_append_text(text, used, USER_GENERATED_CAPACITY, ":");
        used = user_append_decimal(text, used, USER_GENERATED_CAPACITY,
                                   uid);
        used = user_append_text(text, used, USER_GENERATED_CAPACITY, ":");
        used = user_append_text(text, used, USER_GENERATED_CAPACITY, name);
        used = user_append_text(text, used, USER_GENERATED_CAPACITY, ":");
        used = user_append_text(text, used, USER_GENERATED_CAPACITY, home);
        used = user_append_text(text, used, USER_GENERATED_CAPACITY,
                                ":/bin/sh\n");
    } else {
        used = user_append_text(text, used, USER_GENERATED_CAPACITY, ":\n");
    }
    return used;
}

static void user_device_stat(struct user_process *process,
                             enum user_device device,
                             struct linux_stat *stat) {
    for (size_t i = 0; i < sizeof(*stat); i++) {
        ((uint8_t *)stat)[i] = 0;
    }
    stat->device = 4;
    stat->inode = 400 + (uint64_t)device;
    stat->link_count = 1;
    if (user_device_generated(device)) {
        char text[USER_GENERATED_CAPACITY];
        stat->mode = LINUX_MODE_REGULAR | 0644;
        stat->size = (int64_t)user_device_text(process, device, text);
        stat->block_size = 512;
        stat->block_count = (stat->size + 511) / 512;
        return;
    }
    /* Linux major 1 (mem) minors, and 5:0 for /dev/tty. */
    static const uint8_t minor[] = {0, 3, 5, 7, 8, 9, 0};
    stat->mode = LINUX_MODE_CHARACTER | 0666;
    stat->device_type = device == USER_DEVICE_TTY
        ? (5u << 8) : (1u << 8) | minor[device];
    stat->block_size = 4096;
}

static int64_t user_device_read(struct user_process *process,
                                struct user_file_descriptor *file,
                                uint8_t *buffer, size_t length) {
    switch ((enum user_device)file->device) {
    case USER_DEVICE_ZERO:
    case USER_DEVICE_FULL:
        for (size_t i = 0; i < length; i++) {
            buffer[i] = 0;
        }
        return (int64_t)length;
    case USER_DEVICE_RANDOM:
    case USER_DEVICE_URANDOM:
        return user_linux_getrandom((uintptr_t)buffer, length);
    case USER_DEVICE_TTY:
        /* At most one line, as on a terminal. */
        return user_console_read(process, (uintptr_t)buffer,
                                 length > USER_READ_MAX ? USER_READ_MAX
                                                        : length);
    case USER_DEVICE_PASSWD:
    case USER_DEVICE_GROUP: {
        char text[USER_GENERATED_CAPACITY];
        size_t size = user_device_text(process,
                                       (enum user_device)file->device, text);
        size_t copied = 0;
        while (copied < length && file->offset + copied < size) {
            buffer[copied] = (uint8_t)text[file->offset + copied];
            copied++;
        }
        file->offset += copied;
        return (int64_t)copied;
    }
    default:
        return 0;
    }
}

static int64_t user_device_write(struct user_file_descriptor *file,
                                 const char *buffer, size_t length) {
    if (file->device == USER_DEVICE_TTY) {
        if (length > USER_WRITE_MAX) {
            length = USER_WRITE_MAX;
        }
        user_console_write(file->console_error ? 2 : 1, buffer, length);
        return (int64_t)length;
    }
    return file->device == USER_DEVICE_FULL ? -28 : (int64_t)length;
}

static int64_t user_linux_open_file(struct user_process *process,
                                    int64_t directory_descriptor,
                                    uintptr_t path_address, uint64_t flags) {
    const uint64_t supported_flags = LINUX_O_ACCMODE | LINUX_O_CREAT
        | LINUX_O_EXCL | LINUX_O_TRUNC | LINUX_O_APPEND | LINUX_O_DIRECTORY
        | LINUX_O_CLOEXEC | LINUX_O_NOCTTY | LINUX_O_NONBLOCK
        | LINUX_O_LARGEFILE | LINUX_O_NO_EFFECT;
    uint64_t access = flags & LINUX_O_ACCMODE;
    if (process == NULL || (flags & ~supported_flags) != 0
        || access == LINUX_O_ACCMODE
        || ((flags & LINUX_O_TRUNC) != 0 && access == LINUX_O_RDONLY)) {
        return -22;
    }

    char path[USER_FILE_PATH_CAPACITY];
    size_t path_length;
    int64_t copied = user_resolve_path(process, directory_descriptor,
                                       path_address, path, &path_length,
                                       (flags & LINUX_O_NOFOLLOW) == 0);
    if (copied != 0) {
        return copied;
    }
    if ((flags & LINUX_O_NOFOLLOW) != 0) {
        struct vfs_metadata link;
        if (vfs_stat(path, path_length, &link) && link.symlink) {
            return -40;
        }
    }
    bool modifies = access != LINUX_O_RDONLY
        || (flags & (LINUX_O_CREAT | LINUX_O_TRUNC)) != 0;
    enum user_device device = user_device_for_path(path, path_length);
    if (device != USER_DEVICE_NONE) {
        if ((flags & LINUX_O_DIRECTORY) != 0) {
            return -20;
        }
        if ((flags & (LINUX_O_CREAT | LINUX_O_EXCL))
            == (LINUX_O_CREAT | LINUX_O_EXCL)) {
            return -17;
        }
        if (user_device_generated(device) && modifies) {
            return -13;
        }
    } else if (!user_path_allowed(process, path, path_length,
                                  modifies ? PERMISSION_WRITE
                                           : PERMISSION_READ)) {
        return -13;
    }

    size_t descriptor_slot = USER_DESCRIPTOR_CAPACITY;
    for (size_t i = USER_FIRST_FILE_DESCRIPTOR;
         i < USER_DESCRIPTOR_CAPACITY; i++) {
        if (!process->descriptors[i].used) {
            descriptor_slot = i;
            break;
        }
    }
    size_t file_slot = USER_OPEN_FILE_CAPACITY;
    for (size_t i = 0; i < USER_OPEN_FILE_CAPACITY; i++) {
        if (!open_files[i].used) {
            file_slot = i;
            break;
        }
    }
    if (descriptor_slot == USER_DESCRIPTOR_CAPACITY
        || file_slot == USER_OPEN_FILE_CAPACITY) {
        return -24;
    }

    if (device != USER_DEVICE_NONE) {
        open_files[file_slot] = (struct user_file_descriptor) {
            .used = true,
            .references = 1,
            .kind = USER_OPEN_FILE_DEVICE,
            .readable = access != LINUX_O_WRONLY,
            .writable = access != LINUX_O_RDONLY,
            .device = (uint8_t)device,
        };
        process->descriptors[descriptor_slot] = (struct user_descriptor) {
            .used = true,
            .close_on_exec = (flags & LINUX_O_CLOEXEC) != 0,
            .file_slot = (uint16_t)file_slot,
        };
        return (int64_t)descriptor_slot;
    }

    struct vfs_metadata metadata;
    bool exists = vfs_stat(path, path_length, &metadata);
    if (!exists && (flags & LINUX_O_CREAT) == 0) {
        return -2;
    }
    if (!exists && (flags & LINUX_O_CREAT) != 0
        && vfs_path_read_only(path, path_length)) {
        return -30;
    }
    if (exists && (flags & (LINUX_O_CREAT | LINUX_O_EXCL))
                      == (LINUX_O_CREAT | LINUX_O_EXCL)) {
        return -17;
    }
    if (exists && metadata.type == VFS_NODE_DIRECTORY) {
        if (access != LINUX_O_RDONLY
            || (flags & (LINUX_O_CREAT | LINUX_O_TRUNC | LINUX_O_APPEND)) != 0) {
            return -21;
        }
    } else if ((flags & LINUX_O_DIRECTORY) != 0) {
        return -20;
    }
    if (exists && metadata.read_only && access != LINUX_O_RDONLY) {
        return -30;
    }
    if ((!exists || (flags & LINUX_O_TRUNC) != 0)
        && !vfs_create_file(path, path_length,
                            (flags & LINUX_O_TRUNC) != 0)) {
        return -5;
    }
    if (!vfs_stat(path, path_length, &metadata)) {
        return -5;
    }

    vfs_object_handle object;
    if (!vfs_open_object(path, path_length, &object, &metadata)) {
        return -24;
    }

    struct user_file_descriptor *file = &open_files[file_slot];
    *file = (struct user_file_descriptor) {
        .used = true,
        .references = 1,
        .kind = USER_OPEN_FILE_VFS,
        .directory = metadata.type == VFS_NODE_DIRECTORY,
        .readable = access != LINUX_O_WRONLY,
        .writable = metadata.type == VFS_NODE_FILE && access != LINUX_O_RDONLY,
        .append = (flags & LINUX_O_APPEND) != 0,
        .offset = (flags & LINUX_O_APPEND) != 0 ? metadata.size : 0,
        .object = object,
    };
    process->descriptors[descriptor_slot] = (struct user_descriptor) {
        .used = true,
        .close_on_exec = (flags & LINUX_O_CLOEXEC) != 0,
        .file_slot = (uint16_t)file_slot,
    };
    return (int64_t)descriptor_slot;
}

static int64_t user_linux_pipe(struct user_process *process,
                               uintptr_t descriptor_address,
                               uint64_t flags) {
    if (process == NULL
        || (flags & ~((uint64_t)(LINUX_O_CLOEXEC | LINUX_O_NONBLOCK))) != 0) {
        return -22;
    }
    if (!paging_user_range_valid(descriptor_address,
                                 2 * sizeof(uint32_t), true, false)) {
        return -14;
    }
    size_t descriptor_slots[2] = {
        USER_DESCRIPTOR_CAPACITY, USER_DESCRIPTOR_CAPACITY
    };
    size_t descriptor_count = 0;
    for (size_t i = USER_FIRST_FILE_DESCRIPTOR;
         i < USER_DESCRIPTOR_CAPACITY && descriptor_count < 2; i++) {
        if (!process->descriptors[i].used) {
            descriptor_slots[descriptor_count++] = i;
        }
    }
    size_t file_slots[2] = {
        USER_OPEN_FILE_CAPACITY, USER_OPEN_FILE_CAPACITY
    };
    size_t file_count = 0;
    for (size_t i = 0;
         i < USER_OPEN_FILE_CAPACITY && file_count < 2; i++) {
        if (!open_files[i].used) {
            file_slots[file_count++] = i;
        }
    }
    size_t pipe_slot = USER_PIPE_CAPACITY;
    for (size_t i = 0; i < USER_PIPE_CAPACITY; i++) {
        if (!pipes[i].used) {
            pipe_slot = i;
            break;
        }
    }
    if (descriptor_count != 2 || file_count != 2
        || pipe_slot == USER_PIPE_CAPACITY) {
        return -24;
    }

    pipes[pipe_slot] = (struct user_pipe) {
        .used = true,
        .readers = 1,
        .writers = 1,
    };
    open_files[file_slots[0]] = (struct user_file_descriptor) {
        .used = true,
        .references = 1,
        .kind = USER_OPEN_FILE_PIPE_READ,
        .readable = true,
        .pipe_slot = (uint16_t)pipe_slot,
        .nonblocking = (flags & LINUX_O_NONBLOCK) != 0,
    };
    open_files[file_slots[1]] = (struct user_file_descriptor) {
        .used = true,
        .references = 1,
        .kind = USER_OPEN_FILE_PIPE_WRITE,
        .writable = true,
        .pipe_slot = (uint16_t)pipe_slot,
        .nonblocking = (flags & LINUX_O_NONBLOCK) != 0,
    };
    bool close_on_exec = (flags & LINUX_O_CLOEXEC) != 0;
    process->descriptors[descriptor_slots[0]] = (struct user_descriptor) {
        .used = true,
        .close_on_exec = close_on_exec,
        .file_slot = (uint16_t)file_slots[0],
    };
    process->descriptors[descriptor_slots[1]] = (struct user_descriptor) {
        .used = true,
        .close_on_exec = close_on_exec,
        .file_slot = (uint16_t)file_slots[1],
    };
    uint32_t *descriptors = (uint32_t *)descriptor_address;
    descriptors[0] = (uint32_t)descriptor_slots[0];
    descriptors[1] = (uint32_t)descriptor_slots[1];
    return 0;
}

static int64_t user_close_descriptor(struct user_process *process,
                                     uint64_t descriptor) {
    if (process == NULL || descriptor >= USER_DESCRIPTOR_CAPACITY) {
        return -9;
    }
    struct user_descriptor *entry = &process->descriptors[descriptor];
    if (!entry->used) {
        if (descriptor < USER_FIRST_FILE_DESCRIPTOR && !entry->closed) {
            entry->closed = true;
            return 0;
        }
        return -9;
    }
    struct user_file_descriptor *file = user_file_descriptor(process,
                                                              descriptor);
    if (file == NULL || file->references == 0) {
        return -9;
    }
    if (file->references == 1 && !user_close_open_file(file)) {
        return -5;
    }
    file->references--;
    *entry = (struct user_descriptor){0};
    if (descriptor < USER_FIRST_FILE_DESCRIPTOR) {
        entry->closed = true;
    }
    if (file->references == 0) {
        *file = (struct user_file_descriptor){0};
    }
    return 0;
}

static int64_t user_duplicate_descriptor(struct user_process *process,
                                         uint64_t old_descriptor,
                                         uint64_t new_descriptor,
                                         bool exact, bool close_on_exec,
                                         bool reject_same) {
    struct user_file_descriptor *file = user_file_descriptor(
        process, old_descriptor);
    bool console = file == NULL
        && user_descriptor_implicit_console(process, old_descriptor);
    if (file == NULL && !console) {
        return -9;
    }
    if (exact) {
        if (new_descriptor >= USER_DESCRIPTOR_CAPACITY) {
            return -9;
        }
        if (old_descriptor == new_descriptor) {
            return reject_same ? -22 : (int64_t)new_descriptor;
        }
    } else {
        /* The lowest free number from new_descriptor (F_DUPFD's
           minimum); 0-2 are free only once closed. */
        while (new_descriptor < USER_DESCRIPTOR_CAPACITY
               && (process->descriptors[new_descriptor].used
                   || (new_descriptor < USER_FIRST_FILE_DESCRIPTOR
                       && !process->descriptors[new_descriptor].closed))) {
            new_descriptor++;
        }
        if (new_descriptor >= USER_DESCRIPTOR_CAPACITY) {
            return -24;
        }
    }
    if (file != NULL && file->references == UINT32_MAX) {
        return -24;
    }
    size_t console_slot = USER_OPEN_FILE_CAPACITY;
    if (console) {
        for (size_t i = 0; i < USER_OPEN_FILE_CAPACITY; i++) {
            if (!open_files[i].used) {
                console_slot = i;
                break;
            }
        }
        if (console_slot == USER_OPEN_FILE_CAPACITY) {
            return -23; /* ENFILE */
        }
    }
    if (process->descriptors[new_descriptor].used
        || (new_descriptor < USER_FIRST_FILE_DESCRIPTOR
            && !process->descriptors[new_descriptor].closed)) {
        int64_t closed = user_close_descriptor(process, new_descriptor);
        if (closed != 0) {
            return closed;
        }
    }
    if (console) {
        /* A copy of the console is an open /dev/tty, so it can be passed
           on, redirected back and closed like any file. */
        open_files[console_slot] = (struct user_file_descriptor) {
            .used = true,
            .references = 0,
            .kind = USER_OPEN_FILE_DEVICE,
            .readable = true,
            .writable = true,
            .device = USER_DEVICE_TTY,
            .console_error = old_descriptor == 2,
        };
        file = &open_files[console_slot];
    }
    size_t file_slot = (size_t)(file - open_files);
    file->references++;
    process->descriptors[new_descriptor] = (struct user_descriptor) {
        .used = true,
        .close_on_exec = close_on_exec,
        .file_slot = (uint16_t)file_slot,
    };
    return (int64_t)new_descriptor;
}

static void user_close_all_files(struct user_process *process) {
    if (process == NULL) {
        return;
    }
    for (size_t i = 0; i < USER_DESCRIPTOR_CAPACITY; i++) {
        if (process->descriptors[i].used) {
            (void)user_close_descriptor(process, i);
        }
    }
}

static void user_linux_fill_stat(struct linux_stat *stat,
                                 const struct vfs_metadata *metadata) {
    for (size_t i = 0; i < sizeof(*stat); i++) {
        ((uint8_t *)stat)[i] = 0;
    }
    stat->device = metadata->device;
    stat->inode = metadata->inode;
    stat->link_count = metadata->type == VFS_NODE_DIRECTORY ? 2 : 1;
    stat->mode = metadata->type == VFS_NODE_DIRECTORY
        ? LINUX_MODE_DIRECTORY | 0777 : LINUX_MODE_REGULAR | 0666;
    stat->size = (int64_t)metadata->size;
    stat->block_size = 512;
    stat->block_count = (int64_t)((metadata->size + 511) / 512);
}

/* A confined program's own storage is its alone, so stat says so (Wine
   refuses a server folder that others could open). */
static void user_stat_private_mode(const struct user_process *process,
                                   const char *path, size_t length,
                                   struct linux_stat *stat) {
    const char *own = process->identity.private_path;
    size_t own_length = 0;
    while (own[own_length] != '\0') {
        own_length++;
    }
    if (process->identity.confined && own_length != 0
        && user_path_prefix_equal(path, length, own, own_length)) {
        stat->mode &= ~077u;
    }
}

static int64_t user_unix_stat(const char *path, size_t length,
                              struct linux_stat *stat);

/*
 * Whether path is a folder on the way to the confined program's own
 * storage or program folder ("/disk", "/disk/Users", ...). Such a folder
 * may be stat'ed, not listed: Linux programs check each part of a path
 * (sqlite3 resolving links, for one), and the program knows these names
 * already. The same holds for the program's own file and the folders on
 * the way to it: musl's realpath("/proc/self/exe") checks each of them,
 * and Wine finds its libraries that way (docs/windows-programs.md).
 */
static bool user_path_leads_to_own(const struct user_process *process,
                                   const char *path, size_t length) {
    size_t exe_length = process->exe_path_length;
    if (length > 0 && length <= exe_length
        && (length == exe_length || process->exe_path[length] == '/'
            || length == 1)) {
        size_t i = 0;
        while (i < length && process->exe_path[i] == path[i]) {
            i++;
        }
        if (i == length) {
            return true;
        }
    }
    const char *own[2] = {process->identity.private_path,
                          process->identity.program_folder};
    for (size_t k = 0; k < 2; k++) {
        const char *folder = own[k];
        size_t i = 0;
        while (i < length && folder[i] != '\0' && folder[i] == path[i]) {
            i++;
        }
        if (i == length && folder[i] == '/') {
            return true;
        }
        if (length == 1 && path[0] == '/' && folder[0] == '/') {
            return true;
        }
    }
    return false;
}

static int64_t user_linux_stat_path(struct user_process *process,
                                    int64_t directory_descriptor,
                                    uintptr_t path_address,
                                    uintptr_t stat_address, bool follow) {
    if (!paging_user_range_valid(stat_address, sizeof(struct linux_stat),
                                 true, false)) {
        return -14;
    }
    char path[USER_FILE_PATH_CAPACITY];
    size_t path_length;
    int64_t copied = user_resolve_path(process, directory_descriptor,
                                       path_address, path, &path_length,
                                       follow);
    if (copied != 0) {
        return copied;
    }
    enum user_device device = user_device_for_path(path, path_length);
    if (device != USER_DEVICE_NONE) {
        user_device_stat(process, device, (struct linux_stat *)stat_address);
        return 0;
    }
    if (!user_path_allowed(process, path, path_length, PERMISSION_READ)
        && !user_path_leads_to_own(process, path, path_length)) {
        return -13;
    }
    if (user_unix_stat(path, path_length,
                       (struct linux_stat *)stat_address) == 0) {
        ((struct linux_stat *)stat_address)->uid = user_linux_uid(process);
        ((struct linux_stat *)stat_address)->gid = user_linux_uid(process);
        return 0;
    }
    struct vfs_metadata metadata;
    if (!vfs_stat(path, path_length, &metadata)) {
        return -2;
    }
    user_linux_fill_stat((struct linux_stat *)stat_address, &metadata);
    user_stat_private_mode(process, path, path_length,
                           (struct linux_stat *)stat_address);
    if (metadata.symlink) {
        struct linux_stat *stat = (struct linux_stat *)stat_address;
        char target[VFS_LINK_TARGET_MAX + 1];
        size_t target_length = 0;
        (void)vfs_read_link(path, path_length, target, sizeof(target),
                            &target_length);
        stat->mode = LINUX_MODE_LINK | 0777;
        stat->size = (int64_t)target_length;
    }
    ((struct linux_stat *)stat_address)->uid = user_linux_uid(process);
    ((struct linux_stat *)stat_address)->gid = user_linux_uid(process);
    return 0;
}

static int64_t user_enter_directory(struct user_process *process,
                                    const char *path, size_t path_length) {
    if (!user_path_allowed(process, path, path_length, PERMISSION_READ)) {
        return -13;
    }
    struct vfs_metadata metadata;
    if (!vfs_stat(path, path_length, &metadata)) {
        return -2;
    }
    if (metadata.type != VFS_NODE_DIRECTORY) {
        return -20;
    }
    process->cwd_length = path_length;
    for (size_t i = 0; i < path_length; i++) {
        process->cwd[i] = path[i];
    }
    return 0;
}

static int64_t user_linux_change_directory(struct user_process *process,
                                           int64_t directory_descriptor,
                                           uintptr_t path_address) {
    char path[USER_FILE_PATH_CAPACITY];
    size_t path_length;
    int64_t resolved = user_resolve_file_path(process, directory_descriptor,
                                              path_address, path, &path_length);
    if (resolved != 0) {
        return resolved;
    }
    return user_enter_directory(process, path, path_length);
}

/* fchdir */
static int64_t user_linux_change_directory_to(struct user_process *process,
                                              uint64_t descriptor) {
    struct user_file_descriptor *file = user_file_descriptor(process,
                                                             descriptor);
    if (file == NULL) {
        return -9;
    }
    char path[USER_FILE_PATH_CAPACITY];
    size_t path_length;
    if (file->kind != USER_OPEN_FILE_VFS || !file->directory) {
        return -20;
    }
    if (!vfs_object_namespace_path(file->object, path, sizeof(path),
                                   &path_length)) {
        return -2;
    }
    return user_enter_directory(process, path, path_length);
}

/*
 * statfs and fstatfs (struct statfs, 120 bytes): FAT, 4 KiB blocks.
 * shortcut: fixed sizes (1 GiB, half free), as the VFS cannot tell free
 * space yet; read the volume's free count once a program needs it.
 */
static int64_t user_fill_statfs(uintptr_t address) {
    if (!paging_user_range_valid(address, 120, true, false)) {
        return -14;
    }
    uint64_t *words = (uint64_t *)address;
    for (size_t i = 0; i < 15; i++) {
        words[i] = 0;
    }
    words[0] = 0x4d44;     /* f_type: MSDOS_SUPER_MAGIC */
    words[1] = 4096;       /* f_bsize */
    words[2] = 262144;     /* f_blocks */
    words[3] = 131072;     /* f_bfree */
    words[4] = 131072;     /* f_bavail */
    words[8] = 255;        /* f_namelen */
    words[9] = 4096;       /* f_frsize */
    return 0;
}

static int64_t user_linux_statfs(struct user_process *process,
                                 uintptr_t path_address, uintptr_t address) {
    char path[USER_FILE_PATH_CAPACITY];
    size_t path_length;
    int64_t resolved = user_resolve_file_path(process, LINUX_AT_FDCWD,
                                              path_address, path,
                                              &path_length);
    if (resolved != 0) {
        return resolved;
    }
    struct vfs_metadata metadata;
    if (!user_path_allowed(process, path, path_length, PERMISSION_READ)
        && !user_path_leads_to_own(process, path, path_length)) {
        return -13;
    }
    if (!vfs_stat(path, path_length, &metadata)) {
        return -2;
    }
    return user_fill_statfs(address);
}

static int64_t user_linux_get_current_directory(struct user_process *process,
                                                uintptr_t buffer_address,
                                                size_t buffer_size) {
    if (process == NULL || buffer_size <= process->cwd_length) {
        return -34;
    }
    if (!paging_user_range_valid(buffer_address, process->cwd_length + 1,
                                 true, false)) {
        return -14;
    }
    char *buffer = (char *)buffer_address;
    for (size_t i = 0; i < process->cwd_length; i++) {
        buffer[i] = process->cwd[i];
    }
    buffer[process->cwd_length] = '\0';
    return (int64_t)(process->cwd_length + 1);
}

static int64_t user_linux_make_directory(struct user_process *process,
                                         int64_t directory_descriptor,
                                         uintptr_t path_address) {
    char path[USER_FILE_PATH_CAPACITY];
    size_t path_length;
    int64_t resolved = user_resolve_path(process, directory_descriptor,
                                         path_address, path, &path_length,
                                         false);
    if (resolved != 0) {
        return resolved;
    }
    struct vfs_metadata metadata;
    if (!user_path_allowed(process, path, path_length, PERMISSION_WRITE)) {
        /* As on Linux, an existing directory is EEXIST even where the
           program may not write; "mkdir -p" and SDL_GetPrefPath create
           every folder from the root down. Only for paths the program
           may see, so this does not reveal anything else. */
        bool visible = user_path_allowed(process, path, path_length,
                                         PERMISSION_READ)
            || user_path_leads_to_own(process, path, path_length);
        return visible && vfs_stat(path, path_length, &metadata) ? -17 : -13;
    }
    if (vfs_stat(path, path_length, &metadata)) {
        return -17;
    }
    if (vfs_path_read_only(path, path_length)) {
        return -30;
    }
    return vfs_create_directory(path, path_length) ? 0 : -5;
}

static bool user_unix_unlink(const char *path, size_t length);

static int64_t user_linux_remove(struct user_process *process,
                                 int64_t directory_descriptor,
                                 uintptr_t path_address, bool directory) {
    char path[USER_FILE_PATH_CAPACITY];
    size_t path_length;
    int64_t resolved = user_resolve_path(process, directory_descriptor,
                                         path_address, path, &path_length,
                                         false);
    if (resolved != 0) {
        return resolved;
    }
    if (!user_path_allowed(process, path, path_length, PERMISSION_REMOVE)) {
        return -13;
    }
    if (!directory && user_unix_unlink(path, path_length)) {
        return 0;
    }
    struct vfs_metadata metadata;
    if (!vfs_stat(path, path_length, &metadata)) {
        return -2;
    }
    if (metadata.read_only) {
        return -30;
    }
    if (directory && metadata.type != VFS_NODE_DIRECTORY) {
        return -20;
    }
    if (!directory && metadata.type == VFS_NODE_DIRECTORY) {
        return -21;
    }
    bool not_empty;
    if (!vfs_remove(path, path_length, directory, &not_empty)) {
        return not_empty ? -39 : -5;
    }
    return 0;
}

static bool user_path_prefix_equal(const char *path, size_t path_length,
                                   const char *prefix,
                                   size_t prefix_length) {
    if (path_length < prefix_length
        || (path_length != prefix_length && path[prefix_length] != '/')) {
        return false;
    }
    for (size_t i = 0; i < prefix_length; i++) {
        char left = path[i];
        char right = prefix[i];
        if (left >= 'A' && left <= 'Z') left += 'a' - 'A';
        if (right >= 'A' && right <= 'Z') right += 'a' - 'A';
        if (left != right) {
            return false;
        }
    }
    return true;
}

static void user_rewrite_path(char path[], size_t *path_length,
                              const char *old_path, size_t old_length,
                              const char *new_path, size_t new_length) {
    if (!user_path_prefix_equal(path, *path_length, old_path, old_length)) {
        return;
    }
    size_t suffix_length = *path_length - old_length;
    if (new_length + suffix_length >= USER_FILE_PATH_CAPACITY) {
        return;
    }
    if (new_length > old_length) {
        for (size_t i = suffix_length; i > 0; i--) {
            path[new_length + i - 1] = path[old_length + i - 1];
        }
    } else if (new_length < old_length) {
        for (size_t i = 0; i < suffix_length; i++) {
            path[new_length + i] = path[old_length + i];
        }
    }
    for (size_t i = 0; i < new_length; i++) {
        path[i] = new_path[i];
    }
    *path_length = new_length + suffix_length;
}

static bool user_renamed_cwds_fit(const char *old_path, size_t old_length,
                                  size_t new_length) {
    for (size_t slot = 0; slot < SCHEDULER_TASK_CAPACITY; slot++) {
        struct user_process *candidate = &process_slots[slot];
        if (candidate->state != USER_PROCESS_UNUSED
            && user_path_prefix_equal(candidate->cwd, candidate->cwd_length,
                                      old_path, old_length)
            && new_length + candidate->cwd_length - old_length
                >= USER_FILE_PATH_CAPACITY) {
            return false;
        }
    }
    return true;
}

static void user_rewrite_renamed_cwds(const char *old_path,
                                      size_t old_length,
                                      const char *new_path,
                                      size_t new_length) {
    for (size_t slot = 0; slot < SCHEDULER_TASK_CAPACITY; slot++) {
        struct user_process *candidate = &process_slots[slot];
        if (candidate->state == USER_PROCESS_UNUSED) {
            continue;
        }
        user_rewrite_path(candidate->cwd, &candidate->cwd_length,
                          old_path, old_length, new_path, new_length);
    }
}

static int64_t user_linux_rename(struct user_process *process,
                                 int64_t old_directory_descriptor,
                                 uintptr_t old_path_address,
                                 int64_t new_directory_descriptor,
                                 uintptr_t new_path_address) {
    char old_path[USER_FILE_PATH_CAPACITY];
    char new_path[USER_FILE_PATH_CAPACITY];
    size_t old_path_length;
    size_t new_path_length;
    int64_t resolved = user_resolve_path(
        process, old_directory_descriptor, old_path_address,
        old_path, &old_path_length, false);
    if (resolved != 0) {
        return resolved;
    }
    resolved = user_resolve_path(
        process, new_directory_descriptor, new_path_address,
        new_path, &new_path_length, false);
    if (resolved != 0) {
        return resolved;
    }
    if (!user_path_allowed(process, old_path, old_path_length,
                           PERMISSION_REMOVE)
        || !user_path_allowed(process, new_path, new_path_length,
                              PERMISSION_REMOVE)) {
        return -13;
    }
    if (!user_renamed_cwds_fit(old_path, old_path_length,
                               new_path_length)) {
        return -36;
    }
    switch (vfs_rename(old_path, old_path_length, new_path, new_path_length)) {
        case VFS_RENAME_OK:
            user_rewrite_renamed_cwds(old_path, old_path_length,
                                      new_path, new_path_length);
            return 0;
        case VFS_RENAME_NOT_FOUND: return -2;
        case VFS_RENAME_NOT_DIRECTORY: return -20;
        case VFS_RENAME_IS_DIRECTORY: return -21;
        case VFS_RENAME_NOT_EMPTY: return -39;
        case VFS_RENAME_INVALID: return -22;
        case VFS_RENAME_NAME_TOO_LONG: return -36;
        case VFS_RENAME_READ_ONLY: return -30;
        case VFS_RENAME_CROSS_VOLUME: return -18;
        default: return -5;
    }
}

static int64_t user_linux_truncate_path(struct user_process *process,
                                        uintptr_t path_address,
                                        uint64_t new_size) {
    if (new_size > UINT32_MAX) {
        return -27;
    }
    char path[USER_FILE_PATH_CAPACITY];
    size_t path_length;
    int64_t resolved = user_resolve_file_path(process, LINUX_AT_FDCWD,
                                              path_address, path, &path_length);
    if (resolved != 0) {
        return resolved;
    }
    if (!user_path_allowed(process, path, path_length, PERMISSION_WRITE)) {
        return -13;
    }
    struct vfs_metadata metadata;
    if (!vfs_stat(path, path_length, &metadata)) {
        return -2;
    }
    if (metadata.type == VFS_NODE_DIRECTORY) {
        return -21;
    }
    if (metadata.read_only) {
        return -30;
    }
    return vfs_resize_file(path, path_length, (uint32_t)new_size) ? 0 : -5;
}

static int64_t user_linux_truncate_descriptor(struct user_process *process,
                                              uint64_t descriptor,
                                              uint64_t new_size) {
    if (new_size > UINT32_MAX) {
        return -27;
    }
    struct user_file_descriptor *file =
        user_file_descriptor(process, descriptor);
    if (file == NULL) {
        return -9;
    }
    if (file->kind != USER_OPEN_FILE_VFS) {
        return -22;
    }
    if (file->directory) {
        return -21;
    }
    if (!file->writable) {
        return -22;
    }
    return vfs_object_resize(file->object, (uint32_t)new_size) ? 0 : -5;
}

static int64_t user_linux_fstat(struct user_process *process,
                                uint64_t descriptor, uintptr_t stat_address) {
    if (!paging_user_range_valid(stat_address, sizeof(struct linux_stat),
                                 true, false)) {
        return -14;
    }
    struct linux_stat *stat = (struct linux_stat *)stat_address;
    if (descriptor < USER_FIRST_FILE_DESCRIPTOR
        && !process->descriptors[descriptor].used) {
        if (process->descriptors[descriptor].closed) {
            return -9;
        }
        for (size_t i = 0; i < sizeof(*stat); i++) {
            ((uint8_t *)stat)[i] = 0;
        }
        stat->device = 1;
        stat->inode = 100 + descriptor;
        stat->link_count = 1;
        stat->mode = LINUX_MODE_CHARACTER | 0666;
        stat->block_size = 1;
        return 0;
    }
    struct user_file_descriptor *file =
        user_file_descriptor(process, descriptor);
    if (file == NULL) {
        return -9;
    }
    if (file->kind == USER_OPEN_FILE_PIPE_READ
        || file->kind == USER_OPEN_FILE_PIPE_WRITE) {
        for (size_t i = 0; i < sizeof(*stat); i++) {
            ((uint8_t *)stat)[i] = 0;
        }
        stat->device = 2;
        stat->inode = 200 + file->pipe_slot;
        stat->link_count = 1;
        stat->mode = LINUX_MODE_FIFO | 0666;
        stat->block_size = USER_PIPE_BUFFER_CAPACITY;
        return 0;
    }
    if (file->kind == USER_OPEN_FILE_DEVICE) {
        user_device_stat(process, (enum user_device)file->device, stat);
        return 0;
    }
    if (file->kind == USER_OPEN_FILE_SOCKET) {
        for (size_t i = 0; i < sizeof(*stat); i++) {
            ((uint8_t *)stat)[i] = 0;
        }
        stat->device = 3;
        stat->inode = 300 + (uint64_t)(file - open_files);
        stat->link_count = 1;
        stat->mode = 0140000 | 0777; /* S_IFSOCK */
        stat->block_size = 4096;
        return 0;
    }
    struct vfs_metadata metadata;
    if (!vfs_object_metadata(file->object, &metadata)) {
        return -5;
    }
    user_linux_fill_stat(stat, &metadata);
    char object_path[USER_FILE_PATH_CAPACITY];
    size_t object_path_length;
    if (vfs_object_namespace_path(file->object, object_path,
                                  sizeof(object_path), &object_path_length)) {
        user_stat_private_mode(process, object_path, object_path_length,
                               stat);
    }
    stat->uid = user_linux_uid(process);
    stat->gid = user_linux_uid(process);
    return 0;
}

static int64_t user_linux_getdents64(struct user_process *process,
                                     uint64_t descriptor,
                                     uintptr_t buffer_address,
                                     size_t buffer_length) {
    struct user_file_descriptor *file =
        user_file_descriptor(process, descriptor);
    if (file == NULL) {
        return -9;
    }
    if (!file->directory) {
        return -20;
    }
    if (buffer_length == 0 || buffer_length > USER_FILE_IO_MAX) {
        return -22;
    }
    if (!paging_user_range_valid(buffer_address, buffer_length, true, false)) {
        return -14;
    }
    size_t entry_count;
    if (!vfs_object_directory_count(file->object, &entry_count)) {
        return -5;
    }

    size_t written = 0;
    while (file->offset < entry_count + 2) {
        char name[256];
        size_t name_length;
        uint64_t inode;
        uint8_t type;
        if (file->offset == 0) {
            name[0] = '.';
            name[1] = '\0';
            name_length = 1;
            inode = 1;
            type = LINUX_DIRECTORY_TYPE;
        } else if (file->offset == 1) {
            name[0] = '.';
            name[1] = '.';
            name[2] = '\0';
            name_length = 2;
            inode = 1;
            type = LINUX_DIRECTORY_TYPE;
        } else {
            struct vfs_directory_entry entry;
            if (!vfs_object_directory_entry_at(file->object, file->offset - 2,
                                               &entry)) {
                return -5;
            }
            for (size_t i = 0; i <= entry.name_length; i++) {
                name[i] = entry.name[i];
            }
            name_length = entry.name_length;
            inode = entry.inode;
            type = entry.symlink ? LINUX_LINK_TYPE
                : entry.type == VFS_NODE_DIRECTORY
                ? LINUX_DIRECTORY_TYPE : LINUX_REGULAR_TYPE;
        }
        size_t record_length = (offsetof(struct linux_dirent64, name)
            + name_length + 1 + 7) & ~(size_t)7;
        if (record_length > buffer_length - written) {
            if (written == 0) {
                return -22;
            }
            break;
        }
        uint8_t *destination = (uint8_t *)buffer_address + written;
        for (size_t i = 0; i < record_length; i++) {
            destination[i] = 0;
        }
        struct linux_dirent64 *record = (struct linux_dirent64 *)destination;
        record->inode = inode;
        record->next_offset = (int64_t)(file->offset + 1);
        record->record_length = (uint16_t)record_length;
        record->type = type;
        for (size_t i = 0; i <= name_length; i++) {
            record->name[i] = name[i];
        }
        written += record_length;
        file->offset++;
    }
    return (int64_t)written;
}

static int64_t user_copy_exec_string(uintptr_t address,
                                     struct user_exec_vectors *vectors,
                                     uint16_t *offset) {
    if (address == 0 || vectors == NULL || offset == NULL
        || vectors->string_size >= USER_EXEC_STRING_MAX) {
        return -14;
    }
    *offset = (uint16_t)vectors->string_size;
    for (;;) {
        if (vectors->string_size == USER_EXEC_STRING_MAX
            || !paging_user_range_valid(address, 1, false, false)) {
            return -14;
        }
        char character = *(const char *)address;
        vectors->strings[vectors->string_size++] = character;
        if (character == '\0') {
            return 0;
        }
        if (address == UINTPTR_MAX) {
            return -14;
        }
        address++;
    }
}

static int64_t user_copy_exec_vector(uintptr_t vector_address,
                                     bool environment,
                                     struct user_exec_vectors *vectors) {
    if (vectors == NULL || (!environment && vector_address == 0)) {
        return -14;
    }
    if (vector_address == 0) {
        return 0;
    }
    for (size_t i = 0; i < USER_EXEC_VECTOR_MAX; i++) {
        if (vector_address > UINTPTR_MAX - i * sizeof(uintptr_t)
            || !paging_user_range_valid(vector_address
                    + i * sizeof(uintptr_t), sizeof(uintptr_t), false, false)) {
            return -14;
        }
        uintptr_t string_address =
            ((const uintptr_t *)vector_address)[i];
        if (string_address == 0) {
            if (!environment) {
                vectors->argument_count = i;
                return i == 0 ? -22 : 0;
            }
            vectors->environment_count = i;
            return 0;
        }
        uint16_t *offset = environment
            ? &vectors->environment_offsets[i] : &vectors->argument_offsets[i];
        int64_t copied = user_copy_exec_string(string_address, vectors, offset);
        if (copied != 0) {
            return copied;
        }
    }
    return -7;
}

static uintptr_t user_prepare_exec_stack(
    uint8_t *stack, const struct elf_load_plan *plan,
    const struct user_exec_vectors *vectors, uintptr_t interpreter_base,
    const char *exec_path, size_t exec_path_length) {
    /* exec_path NULL: AT_EXECFN points at argv[0] (a program started by
       the kernel, whose argv[0] is its path). */
    if (stack == NULL || plan == NULL || vectors == NULL
        || (exec_path != NULL && exec_path_length == 0)
        || exec_path_length >= USER_FILE_PATH_CAPACITY
        || vectors->argument_count == 0
        || vectors->argument_count > USER_EXEC_VECTOR_MAX
        || vectors->environment_count > USER_EXEC_VECTOR_MAX
        || vectors->string_size > USER_EXEC_STRING_MAX) {
        return 0;
    }
    size_t string_offset = PAGE_SIZE - vectors->string_size;
    for (size_t i = 0; i < vectors->string_size; i++) {
        stack[string_offset + i] = (uint8_t)vectors->strings[i];
    }
    size_t execfn_offset = string_offset + vectors->argument_offsets[0];
    size_t below_strings = string_offset;
    if (exec_path != NULL) {
        if (exec_path_length + 1 > string_offset) {
            return 0;
        }
        execfn_offset = string_offset - exec_path_length - 1;
        for (size_t i = 0; i < exec_path_length; i++) {
            stack[execfn_offset + i] = (uint8_t)exec_path[i];
        }
        stack[execfn_offset + exec_path_length] = '\0';
        below_strings = execfn_offset;
    }
    static const char platform[] = "x86_64";
    if (below_strings < sizeof(platform)) {
        return 0;
    }
    size_t platform_offset = below_strings - sizeof(platform);
    for (size_t i = 0; i < sizeof(platform); i++) {
        stack[platform_offset + i] = (uint8_t)platform[i];
    }
    if (platform_offset < 16) {
        return 0;
    }
    size_t random_offset = (platform_offset - 16) & ~(size_t)15;
    user_fill_random(stack + random_offset);
    size_t word_count = 1 + vectors->argument_count + 1
        + vectors->environment_count + 1 + 36
        + (plan->has_interpreter ? 2 : 0);
    if (word_count > random_offset / sizeof(uint64_t)) {
        return 0;
    }
    size_t stack_offset = (random_offset - word_count * sizeof(uint64_t))
        & ~(size_t)15;
    uint64_t *words = (uint64_t *)(stack + stack_offset);
    size_t word = 0;
    words[word++] = vectors->argument_count;
    for (size_t i = 0; i < vectors->argument_count; i++) {
        words[word++] = USER_STACK_ADDRESS + string_offset
            + vectors->argument_offsets[i];
    }
    words[word++] = 0;
    for (size_t i = 0; i < vectors->environment_count; i++) {
        words[word++] = USER_STACK_ADDRESS + string_offset
            + vectors->environment_offsets[i];
    }
    words[word++] = 0;
    words[word++] = USER_AT_PHDR;
    words[word++] = plan->program_header_address;
    words[word++] = USER_AT_PHENT;
    words[word++] = plan->program_header_size;
    words[word++] = USER_AT_PHNUM;
    words[word++] = plan->program_header_count;
    words[word++] = USER_AT_PAGESZ;
    words[word++] = PAGE_SIZE;
    if (plan->has_interpreter) {
        words[word++] = USER_AT_BASE;
        words[word++] = interpreter_base;
    }
    words[word++] = USER_AT_ENTRY;
    words[word++] = plan->entry_point;
    words[word++] = USER_AT_UID;
    words[word++] = 0;
    words[word++] = USER_AT_EUID;
    words[word++] = 0;
    words[word++] = USER_AT_GID;
    words[word++] = 0;
    words[word++] = USER_AT_EGID;
    words[word++] = 0;
    words[word++] = USER_AT_SECURE;
    words[word++] = 0;
    words[word++] = USER_AT_RANDOM;
    words[word++] = USER_STACK_ADDRESS + random_offset;
    words[word++] = USER_AT_EXECFN;
    words[word++] = USER_STACK_ADDRESS + execfn_offset;
    words[word++] = USER_AT_PLATFORM;
    words[word++] = USER_STACK_ADDRESS + platform_offset;
    words[word++] = USER_AT_HWCAP;
    words[word++] = user_cpu_hwcap();
    words[word++] = USER_AT_HWCAP2;
    words[word++] = 0;
    words[word++] = USER_AT_CLKTCK;
    words[word++] = USER_CLOCK_TICKS_PER_SECOND;
    words[word++] = USER_AT_FLAGS;
    words[word++] = 0;
    words[word++] = USER_AT_NULL;
    words[word] = 0;
    return USER_STACK_ADDRESS + stack_offset;
}

/*
 * Frees the mmap pages without unmapping them (their address space is
 * gone or going). With KEEP_CHUNKS the emptied chunk pages stay, so
 * entries prepared for a new image can still be set.
 */
static bool user_free_mmap_physical(struct user_process *process,
                                    bool keep_chunks) {
    bool released = true;
    for (size_t chunk = user_mmap_next_chunk(process, 0);
         chunk < USER_MMAP_CHUNKS;
         chunk = user_mmap_next_chunk(process, chunk + 1)) {
        struct user_mmap_entry *entries = user_mmap_chunk(process, chunk);
        for (size_t i = 0; i < USER_MMAP_CHUNK_PAGES; i++) {
            if (entries[i].page != 0
                && !user_mmap_free_page(entries[i].page, entries[i].flags)) {
                released = false;
            }
            entries[i] = (struct user_mmap_entry) {0};
        }
        if (!keep_chunks) {
            uint64_t *slot = user_mmap_slot(process, chunk, false);
            if (!physical_page_free(*slot)) {
                released = false;
            }
            *slot = 0;
        }
    }
    if (!keep_chunks && process->mmap_root != 0) {
        if (!user_mmap_free_tables(process->mmap_root, 3)) {
            released = false;
        }
        process->mmap_root = 0;
    }
    return released;
}

static bool user_clone_page_array(const uint64_t source[], size_t count,
                                  uint64_t destination[]) {
    for (size_t i = 0; i < count; i++) {
        if (source[i] == 0) {
            return false;
        }
        destination[i] = physical_page_alloc();
        uint8_t *source_page = physical_page_to_hhdm(source[i]);
        uint8_t *destination_page = physical_page_to_hhdm(destination[i]);
        if (destination[i] == 0 || source_page == NULL
            || destination_page == NULL) {
            for (size_t j = 0; j <= i; j++) {
                if (destination[j] != 0) {
                    (void)physical_page_free(destination[j]);
                    destination[j] = 0;
                }
            }
            return false;
        }
        for (size_t j = 0; j < PAGE_SIZE; j++) {
            destination_page[j] = source_page[j];
        }
    }
    return true;
}

static void user_discard_cloned_process(struct user_process *process) {
    if (process == NULL) {
        return;
    }
    if (process->address_space != 0) {
        (void)paging_address_space_destroy(process->address_space);
        process->address_space = 0;
    }
    (void)release_user_pages(0, process->image_pages,
                             process->image_page_count, 0);
    process->image_page_count = 0;
    process->image_segment_count = 0;
    (void)release_user_pages(0, process->stack_pages, USER_STACK_PAGES, 0);
    (void)release_user_pages(0, process->heap_pages,
                             process->heap_page_count, 0);
    process->heap_page_count = 0;
    (void)user_free_mmap_physical(process, false);
}

static bool user_map_cloned_process(struct user_process *process) {
    if (process == NULL) return false;
    for (size_t i = 0; i < process->image_segment_count; i++) {
        const struct user_image_segment *segment = &process->image_segments[i];
        if (segment->page_index > process->image_page_count
            || segment->page_count
                > process->image_page_count - segment->page_index
            || map_user_pages(segment->base,
                              process->image_pages + segment->page_index,
                              segment->page_count,
                              user_segment_paging_flags(segment->flags))
                != segment->page_count) return false;
    }
    if (map_user_pages(USER_STACK_BASE, process->stack_pages,
                       USER_STACK_PAGES,
                       PAGING_USER | PAGING_WRITABLE | PAGING_NO_EXECUTE)
            != USER_STACK_PAGES
        || map_user_pages(process->heap_base, process->heap_pages,
                          process->heap_page_count,
                          PAGING_USER | PAGING_WRITABLE | PAGING_NO_EXECUTE)
            != process->heap_page_count) {
        return false;
    }
    for (size_t chunk = user_mmap_next_chunk(process, 0);
         chunk < USER_MMAP_CHUNKS;
         chunk = user_mmap_next_chunk(process, chunk + 1)) {
        const struct user_mmap_entry *entries = user_mmap_chunk(process, chunk);
        for (size_t j = 0; entries != NULL && j < USER_MMAP_CHUNK_PAGES; j++) {
            size_t i = chunk * USER_MMAP_CHUNK_PAGES + j;
            uint64_t flags = user_mmap_paging_flags(entries[j].flags);
            if (entries[j].page != 0
                && flags != USER_MMAP_RESERVED
                && (flags == 0
                    || !paging_map_page(USER_MMAP_BASE + i * PAGE_SIZE,
                                        entries[j].page, flags))) {
                return false;
            }
        }
    }
    return true;
}

static struct user_thread *user_current_thread(struct user_process *process) {
    size_t slot = scheduler_current_slot();
    if (slot >= SCHEDULER_TASK_CAPACITY || !user_threads[slot].active
        || user_threads[slot].process != process) {
        return NULL;
    }
    return &user_threads[slot];
}

static struct user_futex_queue *user_futex_queue(
    struct user_process *process, uintptr_t address, bool create) {
    struct user_futex_queue *unused = NULL;
    for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY; i++) {
        if (futex_queues[i].used && futex_queues[i].process == process
            && futex_queues[i].address == address) {
            return &futex_queues[i];
        }
        if (!futex_queues[i].used && unused == NULL) {
            unused = &futex_queues[i];
        }
    }
    if (!create || unused == NULL) {
        return NULL;
    }
    *unused = (struct user_futex_queue) {
        .used = true,
        .process = process,
        .address = address,
    };
    return unused;
}

static size_t user_futex_wake_locked(struct user_process *process,
                                     uintptr_t address, size_t maximum) {
    struct user_futex_queue *queue = user_futex_queue(process, address, false);
    if (queue == NULL) {
        return 0;
    }
    size_t woken = scheduler_wake_event_count(queue, maximum);
    if (woken != 0) {
        queue->woken++;
    }
    return woken;
}

static void user_wall_time(uint64_t *seconds, uint64_t *nanoseconds);

/*
 * futex: WAIT and WAKE, and the BITSET forms (the bitset is not kept:
 * every waiter matches). WAIT's timeout is relative; WAIT_BITSET's is
 * absolute, on CLOCK_MONOTONIC or with FUTEX_CLOCK_REALTIME on
 * CLOCK_REALTIME. Waits end on timer ticks (10 ms).
 */
static int64_t user_linux_futex(struct user_process *process,
                                const struct linux_syscall_frame *frame) {
    uintptr_t address = (uintptr_t)frame->rdi;
    uint32_t operation = (uint32_t)frame->rsi;
    uint32_t command = operation & ~(uint32_t)(LINUX_FUTEX_PRIVATE_FLAG
                                               | LINUX_FUTEX_CLOCK_REALTIME);
    if (command == LINUX_FUTEX_WAKE_BITSET) {
        command = LINUX_FUTEX_WAKE;
    }
    bool absolute = command == LINUX_FUTEX_WAIT_BITSET;
    if (absolute) {
        command = LINUX_FUTEX_WAIT;
    }
    if (process == NULL || (address & (sizeof(uint32_t) - 1)) != 0
        || (operation & ~(uint32_t)(LINUX_FUTEX_PRIVATE_FLAG
                                    | LINUX_FUTEX_CLOCK_REALTIME | 0x7f)) != 0
        || (command != LINUX_FUTEX_WAIT && command != LINUX_FUTEX_WAKE)
        || ((operation & LINUX_FUTEX_CLOCK_REALTIME) != 0 && !absolute)) {
        return -22;
    }
    if (!paging_user_range_valid(address, sizeof(uint32_t),
                                 command == LINUX_FUTEX_WAIT, false)) {
        return -14;
    }
    if (command == LINUX_FUTEX_WAKE) {
        uint64_t flags;
        __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
        size_t maximum = frame->rdx > SIZE_MAX ? SIZE_MAX : (size_t)frame->rdx;
        size_t woken = user_futex_wake_locked(process, address, maximum);
        if ((flags & (1u << 9)) != 0) {
            __asm__ volatile ("sti" : : : "memory");
        }
        return (int64_t)woken;
    }
    uint64_t deadline = 0; /* 0: no timeout */
    if (frame->r10 != 0) {
        if (!paging_user_range_valid((uintptr_t)frame->r10,
                                     sizeof(struct linux_timespec), false,
                                     false)) {
            return -14;
        }
        const struct linux_timespec *time =
            (const struct linux_timespec *)(uintptr_t)frame->r10;
        if (time->seconds < 0 || time->nanoseconds < 0
            || time->nanoseconds >= 1000000000) {
            return -22;
        }
        uint64_t wait = (uint64_t)time->seconds * 1000000000ULL
            + (uint64_t)time->nanoseconds;
        if (absolute) {
            uint64_t seconds;
            uint64_t nanoseconds;
            if ((operation & LINUX_FUTEX_CLOCK_REALTIME) != 0) {
                user_wall_time(&seconds, &nanoseconds);
            } else {
                timer_monotonic_time(&seconds, &nanoseconds);
            }
            uint64_t now = seconds * 1000000000ULL + nanoseconds;
            wait = wait > now ? wait - now : 0;
        }
        if (wait > 30ULL * 24 * 3600 * 1000000000ULL) {
            wait = 30ULL * 24 * 3600 * 1000000000ULL;
        }
        /* At least one tick, so a short wait still sleeps. */
        deadline = timer_ticks() + wait / 10000000ULL + 1;
        if (wait == 0) {
            deadline = timer_ticks();
        }
    }

    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    if (*(volatile uint32_t *)address != (uint32_t)frame->rdx) {
        if ((flags & (1u << 9)) != 0) {
            __asm__ volatile ("sti" : : : "memory");
        }
        return -11;
    }
    struct user_futex_queue *queue = user_futex_queue(process, address, true);
    if (queue == NULL) {
        if ((flags & (1u << 9)) != 0) {
            __asm__ volatile ("sti" : : : "memory");
        }
        return -11;
    }
    if (deadline != 0 && timer_ticks() >= deadline) {
        if ((flags & (1u << 9)) != 0) {
            __asm__ volatile ("sti" : : : "memory");
        }
        return -110; /* ETIMEDOUT */
    }
    queue->waiters++;
    size_t woken_before = queue->woken;
    bool blocked = scheduler_block_current_until_locked(queue, deadline);
    bool woken = queue->woken != woken_before;
    queue->waiters--;
    if (queue->waiters == 0) {
        *queue = (struct user_futex_queue) {0};
    }
    if ((flags & (1u << 9)) != 0) {
        __asm__ volatile ("sti" : : : "memory");
    }
    if (!blocked) {
        return -11;
    }
    return woken || deadline == 0 ? 0 : -110;
}

static int64_t user_linux_clone_thread(struct user_process *process,
                                       const struct linux_syscall_frame *frame) {
    const uint64_t required = LINUX_CLONE_VM | LINUX_CLONE_FS
        | LINUX_CLONE_FILES | LINUX_CLONE_SIGHAND | LINUX_CLONE_THREAD
        | LINUX_CLONE_SYSVSEM;
    const uint64_t allowed = required | LINUX_CLONE_SETTLS
        | LINUX_CLONE_PARENT_SETTID | LINUX_CLONE_CHILD_CLEARTID
        | LINUX_CLONE_CHILD_SETTID | LINUX_CLONE_DETACHED;
    struct user_thread *parent = user_current_thread(process);
    uintptr_t stack = (uintptr_t)frame->rsi;
    uintptr_t parent_tid = (uintptr_t)frame->rdx;
    uintptr_t child_tid = (uintptr_t)frame->r10;
    uintptr_t tls = (uintptr_t)frame->r8;
    if (parent == NULL || (frame->rdi & required) != required
        || (frame->rdi & ~allowed) != 0 || stack < sizeof(uint64_t)
        || !paging_user_range_valid(stack - sizeof(uint64_t),
                                    sizeof(uint64_t), true, false)
        || ((frame->rdi & LINUX_CLONE_PARENT_SETTID) != 0
            && !paging_user_range_valid(parent_tid, sizeof(uint32_t),
                                        true, false))
        || ((frame->rdi & (LINUX_CLONE_CHILD_CLEARTID
                           | LINUX_CLONE_CHILD_SETTID)) != 0
            && !paging_user_range_valid(child_tid, sizeof(uint32_t),
                                        true, false))
        || ((frame->rdi & LINUX_CLONE_SETTLS) != 0
            && !paging_user_range_valid(tls, 1, false, false))) {
        return -22;
    }
    struct user_thread_job *job = NULL;
    for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY - 1; i++) {
        if (!thread_jobs[i].active) {
            job = &thread_jobs[i];
            break;
        }
    }
    if (job == NULL || next_process_id == 0) {
        return -11;
    }
    uint64_t thread_id = __atomic_fetch_add(&next_process_id, 1,
                                             __ATOMIC_RELAXED);
    *job = (struct user_thread_job) {
        .active = true,
        .thread_id = thread_id,
        .process = process,
        .stack_pointer = stack,
        .clear_child_tid = (frame->rdi & LINUX_CLONE_CHILD_CLEARTID) != 0
            ? child_tid : 0,
        .signal_mask = parent->signal_mask,
        .gs_base = scheduler_user_gs_base(),
        .frame = *frame,
    };
    job->frame.rax = 0;
    scheduler_user_tls(job->tls);
    if ((frame->rdi & LINUX_CLONE_SETTLS) != 0) {
        job->frame.fs_base = tls;
    }
    if (!scheduler_spawn(user_thread_worker, job, &job->task_id)) {
        *job = (struct user_thread_job) {0};
        return -11;
    }
    if ((frame->rdi & LINUX_CLONE_PARENT_SETTID) != 0) {
        *(uint32_t *)parent_tid = (uint32_t)thread_id;
    }
    if ((frame->rdi & LINUX_CLONE_CHILD_SETTID) != 0) {
        *(uint32_t *)child_tid = (uint32_t)thread_id;
    }
    process->active_threads++;
    return (int64_t)thread_id;
}

/* CHILD_STACK: where the child's stack pointer starts (clone with a
   stack), or 0 for the parent's. */
static int64_t user_linux_fork(struct user_process *parent,
                               const struct linux_syscall_frame *frame,
                               uintptr_t child_stack) {
    if (parent == NULL || frame == NULL || next_process_id == 0) {
        return -11;
    }
    /* The stack may be the initial page or mmap memory (the SDK's crt0
       moves it there); both are copied for the child. */
    uintptr_t user_stack = child_stack != 0
        ? child_stack : scheduler_linux_syscall_user_stack();
    if (user_stack < USER_APP_MIN_ADDRESS + sizeof(uint64_t)
        || user_stack >= USER_ADDRESS_LIMIT
        || !paging_user_range_valid(user_stack - sizeof(uint64_t),
                                    sizeof(uint64_t), true, false)) {
        return -14;
    }
    struct user_child_job *job = NULL;
    for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY - 1; i++) {
        if (child_jobs[i].state == USER_CHILD_UNUSED) {
            job = &child_jobs[i];
            break;
        }
    }
    if (job == NULL) {
        return -11;
    }
    for (size_t i = 0; i < USER_DESCRIPTOR_CAPACITY; i++) {
        if (!parent->descriptors[i].used) {
            continue;
        }
        uint16_t file_slot = parent->descriptors[i].file_slot;
        if (file_slot >= USER_OPEN_FILE_CAPACITY
            || !open_files[file_slot].used
            || open_files[file_slot].references == UINT32_MAX) {
            return -24;
        }
    }

    /* Too large for the kernel stack. fork does not block, so one copy
       is enough. */
    static struct user_process fork_child;
    struct user_process *child = &fork_child;
    *child = (struct user_process) {0};
    child->fault_status = parent->fault_status;
    child->faulted = false;
    child->elf_image = parent->elf_image;
    child->initial_break = parent->initial_break;
    child->current_break = parent->current_break;
    child->heap_base = parent->heap_base;
    child->heap_page_count = parent->heap_page_count;
    child->image_segment_count = parent->image_segment_count;
    child->image_page_count = parent->image_page_count;
    for (size_t i = 0; i < LINUX_SIGNAL_COUNT; i++) {
        child->signal_actions[i] = parent->signal_actions[i];
    }
    for (size_t i = 0; i < parent->image_segment_count; i++) {
        child->image_segments[i] = parent->image_segments[i];
    }
    child->identity = parent->identity;
    for (size_t i = 0; i < sizeof(child->name); i++) {
        child->name[i] = parent->name[i];
    }
    for (size_t i = 0; i < parent->exe_path_length; i++) {
        child->exe_path[i] = parent->exe_path[i];
    }
    child->exe_path_length = parent->exe_path_length;
    child->cwd_length = parent->cwd_length;
    for (size_t i = 0; i < parent->cwd_length; i++) {
        child->cwd[i] = parent->cwd[i];
    }
    bool cloned = user_clone_page_array(parent->image_pages,
                                         parent->image_page_count,
                                         child->image_pages)
        && user_clone_page_array(parent->stack_pages, USER_STACK_PAGES,
                                 child->stack_pages)
        && user_clone_page_array(parent->heap_pages,
                                 parent->heap_page_count,
                                 child->heap_pages);
    for (size_t chunk = user_mmap_next_chunk(parent, 0);
         cloned && chunk < USER_MMAP_CHUNKS;
         chunk = user_mmap_next_chunk(parent, chunk + 1)) {
        const struct user_mmap_entry *source = user_mmap_chunk(parent, chunk);
        size_t first = chunk * USER_MMAP_CHUNK_PAGES;
        cloned = user_mmap_prepare(child, first, USER_MMAP_CHUNK_PAGES);
        struct user_mmap_entry *destination = cloned
            ? user_mmap_chunk(child, chunk) : NULL;
        for (size_t i = 0; cloned && i < USER_MMAP_CHUNK_PAGES; i++) {
            destination[i].flags = source[i].flags;
            if (source[i].page != 0
                && (source[i].flags & USER_MMAP_SHARED_PAGE) != 0) {
                destination[i].page = source[i].page;
                user_shared_pages[USER_MMAP_SHARE_ENTRY(source[i].flags)]
                    .users++;
            } else if (source[i].page != 0) {
                cloned = user_clone_page_array(&source[i].page, 1,
                                               &destination[i].page);
            }
        }
    }
    if (!cloned) {
        user_discard_cloned_process(child);
        return -12;
    }

    uint64_t parent_address_space = parent->address_space;
    bool kernel_active = scheduler_activate_current_address_space(
        paging_kernel_address_space());
    bool address_space_created = kernel_active
        && paging_address_space_create(&child->address_space);
    bool child_active = address_space_created
        && scheduler_activate_current_address_space(child->address_space);
    bool mapped = child_active && user_map_cloned_process(child);
    bool parent_restored = kernel_active
        && scheduler_activate_current_address_space(parent_address_space);
    if (!mapped || !parent_restored) {
        if (!parent_restored) {
            console_write_string("OPOS: fork could not restore parent address space\n");
            __asm__ volatile ("cli");
            for (;;) {
                __asm__ volatile ("hlt");
            }
        }
        user_discard_cloned_process(child);
        return -12;
    }

    *job = (struct user_child_job) {
        .parent_process_id = parent->id,
        .forked = true,
        .fork_stack_pointer = user_stack,
        .fork_frame = *frame,
        .fork_signal_mask = user_current_thread(parent)->signal_mask,
        .fork_gs_base = scheduler_user_gs_base(),
        .state = USER_CHILD_RUNNING,
        .started = true,
    };
    job->fork_frame.rax = 0;
    scheduler_user_tls(job->fork_tls);
    if (!scheduler_spawn(user_child_worker, job, &job->task_id)) {
        job->state = USER_CHILD_UNUSED;
        user_discard_cloned_process(child);
        return -11;
    }
    size_t child_slot;
    if (!scheduler_task_slot(job->task_id, &child_slot)
        || child_slot >= SCHEDULER_TASK_CAPACITY
        || !process_resource_state_clean(&process_slots[child_slot])) {
        console_write_string("OPOS: fork scheduler slot ownership failed\n");
        __asm__ volatile ("cli");
        for (;;) {
            __asm__ volatile ("hlt");
        }
    }
    child->id = __atomic_fetch_add(&next_process_id, 1, __ATOMIC_RELAXED);
    child->state = USER_PROCESS_RUNNING;
    child->active_threads = 1;
    for (size_t i = 0; i < USER_DESCRIPTOR_CAPACITY; i++) {
        child->descriptors[i] = parent->descriptors[i];
        if (parent->descriptors[i].used) {
            open_files[child->descriptors[i].file_slot].references++;
        }
    }
    process_slots[child_slot] = *child;
    job->process_id = child->id;
    return (int64_t)child->id;
}

static int64_t user_linux_execve(struct user_process *process,
                                 struct linux_syscall_frame *frame) {
    if (process->active_threads != 1) {
        return -16;
    }
    char path[USER_FILE_PATH_CAPACITY];
    size_t path_length;
    int64_t resolved = user_resolve_file_path(
        process, LINUX_AT_FDCWD, (uintptr_t)frame->rdi, path, &path_length);
    if (resolved != 0) {
        return resolved;
    }
    if (!permission_program_may_run(&process->identity, path, path_length)) {
        return -13;
    }
    struct user_exec_vectors vectors = {0};
    int64_t copied = user_copy_exec_vector((uintptr_t)frame->rsi, false,
                                           &vectors);
    if (copied == 0) {
        copied = user_copy_exec_vector((uintptr_t)frame->rdx, true, &vectors);
    }
    if (copied != 0) {
        return copied;
    }

    size_t task_slot = scheduler_current_slot();
    if (task_slot >= SCHEDULER_TASK_CAPACITY) {
        return -5;
    }
    uint8_t *exec_image = NULL;
    size_t image_size = 0;
    int64_t read_result = user_read_exec_image(task_slot, path, path_length,
                                               &exec_image, &image_size);
    if (read_result != 0) {
        return read_result;
    }
    struct elf_load_plan plan = {0};
    if (!elf_inspect_user_image(exec_image, image_size,
                                PAGE_SIZE, USER_PIE_BASE,
                                USER_APP_MIN_ADDRESS,
                                USER_MMAP_DEFAULT, &plan)) {
        return -8;
    }
    struct elf_load_plan interpreter_plan = {0};
    size_t interpreter_size = 0;
    uint8_t *interpreter_image = NULL;
    if (plan.has_interpreter) {
        if (plan.interpreter_path_length == 0
            || plan.interpreter_path[0] != '/'
            || !user_path_allowed(process, plan.interpreter_path,
                                  plan.interpreter_path_length,
                                  PERMISSION_READ)) {
            return -13;
        }
        int64_t read = user_read_image(USER_IMAGE_INTERPRETER, task_slot,
                                       plan.interpreter_path,
                                       plan.interpreter_path_length,
                                       &interpreter_image, &interpreter_size);
        if (read != 0) {
            return read == -7 ? -8 : read;
        }
        if (!elf_inspect_user_interpreter(
                interpreter_image, interpreter_size,
                PAGE_SIZE, USER_MMAP_DEFAULT, USER_MMAP_DEFAULT,
                USER_STACK_BASE,
                &interpreter_plan)) {
            return -8;
        }
    }

    struct user_load_pages *load = user_load_pages_begin(task_slot);
    if (load == NULL) {
        return -12;
    }
    uint64_t *image_physical = load->image_physical;
    uint8_t **image_buffers = load->image_buffers;
    uint64_t *interpreter_physical = load->interpreter_physical;
    uint8_t **interpreter_buffers = load->interpreter_buffers;
    uint64_t stack_physical[USER_STACK_PAGES] = {0};
    uint8_t *stack_buffers[USER_STACK_PAGES] = {0};
    if (!allocate_user_pages(plan.total_page_count, image_physical,
                             image_buffers)
        || !allocate_user_pages(interpreter_plan.total_page_count,
                                interpreter_physical, interpreter_buffers)
        || !allocate_user_pages(USER_STACK_PAGES, stack_physical,
                                stack_buffers)) {
        release_user_pages(0, image_physical, plan.total_page_count, 0);
        release_user_pages(0, interpreter_physical,
                           interpreter_plan.total_page_count, 0);
        release_user_pages(0, stack_physical, USER_STACK_PAGES, 0);
        return -12;
    }
    zero_user_pages(plan.total_page_count, image_buffers);
    zero_user_pages(interpreter_plan.total_page_count, interpreter_buffers);
    zero_user_pages(USER_STACK_PAGES, stack_buffers);
    if (!elf_load_user_image(exec_image, image_size, &plan,
                             image_buffers, plan.total_page_count, PAGE_SIZE)
        || (plan.has_interpreter
            && !elf_load_user_image(
                interpreter_image, interpreter_size,
                &interpreter_plan, interpreter_buffers,
                interpreter_plan.total_page_count, PAGE_SIZE))) {
        release_user_pages(0, image_physical, plan.total_page_count, 0);
        release_user_pages(0, interpreter_physical,
                           interpreter_plan.total_page_count, 0);
        release_user_pages(0, stack_physical, USER_STACK_PAGES, 0);
        return -8;
    }
    uintptr_t initial_stack = user_prepare_exec_stack(stack_buffers[USER_STACK_ARGUMENT_PAGE], &plan,
                                                       &vectors,
                                                       plan.has_interpreter
                                                           ? USER_MMAP_DEFAULT : 0,
                                                       path, path_length);
    if (initial_stack == 0) {
        release_user_pages(0, image_physical, plan.total_page_count, 0);
        release_user_pages(0, interpreter_physical,
                           interpreter_plan.total_page_count, 0);
        release_user_pages(0, stack_physical, USER_STACK_PAGES, 0);
        return -7;
    }

    struct permission_identity next_identity = process->identity;
    permission_apply_program(&next_identity, path, path_length, exec_image,
                             image_size);
    /* The image is in its pages now. */
    exec_image = NULL;
    user_image_buffers_trim(task_slot);

    uint64_t old_address_space = process->address_space;
    uint64_t new_address_space = 0;
    bool kernel_space_active = scheduler_activate_current_address_space(
        paging_kernel_address_space());
    bool new_space_created = kernel_space_active
        && paging_address_space_create(&new_address_space);
    if (!new_space_created
        || !scheduler_activate_current_address_space(new_address_space)) {
        if (new_address_space != 0) {
            (void)paging_address_space_destroy(new_address_space);
        }
        if (kernel_space_active) {
            (void)scheduler_activate_current_address_space(old_address_space);
        }
        release_user_pages(0, image_physical, plan.total_page_count, 0);
        release_user_pages(0, interpreter_physical,
                           interpreter_plan.total_page_count, 0);
        release_user_pages(0, stack_physical, USER_STACK_PAGES, 0);
        return -12;
    }
    size_t image_mapped[ELF_MAX_LOAD_SEGMENTS] = {0};
    size_t interpreter_mapped[ELF_MAX_LOAD_SEGMENTS] = {0};
    bool image_mapped_all = map_elf_plan(&plan, image_physical, image_mapped);
    bool interpreter_mapped_all = image_mapped_all
        && (!plan.has_interpreter
            || map_elf_plan(&interpreter_plan, interpreter_physical,
                            interpreter_mapped));
    bool stack_mapped = interpreter_mapped_all
        && map_user_pages(USER_STACK_BASE, stack_physical, USER_STACK_PAGES,
                          PAGING_USER | PAGING_WRITABLE | PAGING_NO_EXECUTE)
               == USER_STACK_PAGES;
    bool image_valid = stack_mapped
        && elf_plan_permissions_valid(&plan)
        && (!plan.has_interpreter
            || elf_plan_permissions_valid(&interpreter_plan))
        && paging_user_range_valid(USER_STACK_BASE,
                                   USER_STACK_PAGES * PAGE_SIZE, true, false)
        && !paging_user_range_valid(USER_STACK_BASE,
                                    USER_STACK_PAGES * PAGE_SIZE, false, true)
        && user_mmap_prepare_interpreter(process, &interpreter_plan);
    if (!image_valid) {
        (void)scheduler_activate_current_address_space(old_address_space);
        (void)paging_address_space_destroy(new_address_space);
        release_user_pages(0, image_physical, plan.total_page_count, 0);
        release_user_pages(0, interpreter_physical,
                           interpreter_plan.total_page_count, 0);
        release_user_pages(0, stack_physical, USER_STACK_PAGES, 0);
        return -12;
    }

    if (!paging_address_space_destroy(old_address_space)) {
        console_write_string("OPOS: execve could not release old page tables\n");
    }
    bool old_image_freed = release_user_pages(
        0, process->image_pages, process->image_page_count, 0);
    bool old_stack_freed = release_user_pages(0, process->stack_pages,
                                              USER_STACK_PAGES, 0);
    bool old_heap_freed = release_user_pages(
        0, process->heap_pages, process->heap_page_count, 0);
    bool old_mmap_freed = user_free_mmap_physical(process, true);
    if (!old_image_freed || !old_stack_freed
        || !old_heap_freed || !old_mmap_freed) {
        console_write_string("OPOS: execve leaked old image pages\n");
    }

    process->address_space = new_address_space;
    process->elf_image = true;
    process->faulted = false;
    process->fault_status = 0;
    const struct elf_load_segment *writable =
        &plan.segments[plan.writable_segment];
    process->initial_break = writable->address + writable->memory_size;
    process->current_break = process->initial_break;
    process->heap_base = (process->initial_break + PAGE_SIZE - 1)
        & ~(uintptr_t)(PAGE_SIZE - 1);
    process->heap_page_count = 0;
    user_set_process_name(process, path, path_length);
    process->image_segment_count = plan.segment_count;
    process->image_page_count = plan.total_page_count;
    for (size_t i = 0; i < plan.segment_count; i++) {
        process->image_segments[i] = (struct user_image_segment) {
            .base = plan.segments[i].mapping_base,
            .page_index = plan.segments[i].page_index,
            .page_count = plan.segments[i].page_count,
            .flags = plan.segments[i].flags,
        };
    }
    for (size_t i = 0; i < plan.total_page_count; i++) {
        process->image_pages[i] = image_physical[i];
    }
    if (plan.has_interpreter) {
        user_mmap_record_interpreter(process, &interpreter_plan,
                                     interpreter_physical);
    }
    /* Chunks of the old image that the new one does not use. */
    user_mmap_trim(process, 0, USER_MMAP_MAX_PAGES);
    for (size_t i = 0; i < USER_STACK_PAGES; i++) {
        process->stack_pages[i] = stack_physical[i];
    }
    bool entering_confinement = next_identity.confined
        && !process->identity.confined;
    for (size_t i = 0; i < USER_DESCRIPTOR_CAPACITY; i++) {
        if (process->descriptors[i].used
            && (process->descriptors[i].close_on_exec
                || (entering_confinement
                    && open_files[process->descriptors[i].file_slot].kind
                           == USER_OPEN_FILE_VFS))) {
            uint16_t slot = process->descriptors[i].file_slot;
            if (user_close_descriptor(process, i) != 0
                && entering_confinement
                && open_files[slot].kind == USER_OPEN_FILE_VFS) {
                /* Even on a VFS close failure, the new image must not
                   inherit a file handle outside its grants. */
                process->descriptors[i] = (struct user_descriptor){0};
                open_files[slot] = (struct user_file_descriptor){0};
            }
        }
    }
    process->identity = next_identity;
    for (size_t i = 0; i < LINUX_SIGNAL_COUNT; i++) {
        if (process->signal_actions[i].handler != LINUX_SIG_IGN) {
            process->signal_actions[i] = (struct linux_signal_action) {0};
        }
    }

    *frame = (struct linux_syscall_frame) {
        .instruction_pointer = plan.has_interpreter
            ? interpreter_plan.entry_point : plan.entry_point,
        .flags = 0x202,
        .fs_base = 0,
    };
    scheduler_set_user_gs_base(0);
    scheduler_set_user_tls((const uint64_t[3]){0, 0, 0});
    struct user_thread *exec_thread = user_current_thread(process);
    if (exec_thread != NULL) {
        exec_thread->alt_stack = 0;
        exec_thread->alt_stack_size = 0;
    }
    scheduler_reset_fpu_state();
    scheduler_linux_syscall_set_user_stack(initial_stack);
    return 0;
}

/*
 * OPOS native calls. They use the SYSCALL instruction like the Linux ABI,
 * with numbers 0x4f500000 and up ("OP"), which Linux never uses. The SDK
 * (sdk/include/opos.h) documents them; numbers and structures are only
 * ever added to, never changed, so old programs keep working.
 */
#define OPOS_SYSCALL_BASE 0x4f500000ULL
#define OPOS_SYSCALL_ABI_VERSION (OPOS_SYSCALL_BASE + 0)
#define OPOS_SYSCALL_USER_INFO (OPOS_SYSCALL_BASE + 1)
#define OPOS_SYSCALL_APP_STORAGE (OPOS_SYSCALL_BASE + 2)
#define OPOS_SYSCALL_PICK_FILE (OPOS_SYSCALL_BASE + 3)
#define OPOS_SYSCALL_SAVE_FILE (OPOS_SYSCALL_BASE + 4)
#define OPOS_ABI_VERSION 1
#define OPOS_USER_ADMIN 1u
#define OPOS_USER_ACCOUNT 2u

struct opos_user_info {
    uint32_t size;
    uint32_t flags;
    char name[32];
    char home[128];
};

static int64_t user_opos_user_info(const struct user_process *process,
                                   uintptr_t address) {
    if (!paging_user_range_valid(address, sizeof(uint32_t), false, false)) {
        return -14;
    }
    /* The caller states how much room it has, so a newer kernel can grow
       the structure without writing past an older program's copy. */
    uint32_t size = *(const uint32_t *)address;
    if (size < sizeof(struct opos_user_info)) {
        return -22;
    }
    if (!paging_user_range_valid(address, sizeof(struct opos_user_info),
                                 true, false)) {
        return -14;
    }
    struct opos_user_info info = {.size = sizeof(info)};
    if (process->identity.admin) {
        info.flags |= OPOS_USER_ADMIN;
    }
    size_t account = process->identity.account;
    if (account != PERMISSION_NO_ACCOUNT && account < accounts_count()) {
        info.flags |= OPOS_USER_ACCOUNT;
        const char *name = accounts_name(account);
        size_t length = 0;
        while (name[length] != '\0' && length + 1 < sizeof(info.name)) {
            info.name[length] = name[length];
            length++;
        }
        static const char root[] = ACCOUNT_HOME_ROOT "/";
        size_t used = 0;
        for (size_t i = 0; root[i] != '\0'; i++) {
            info.home[used++] = root[i];
        }
        for (size_t i = 0; i < length && used + 1 < sizeof(info.home); i++) {
            info.home[used++] = name[i];
        }
    }
    *(struct opos_user_info *)address = info;
    return 0;
}

static int64_t user_opos_app_storage(const struct user_process *process,
                                      uintptr_t address, size_t capacity) {
    const char *path = process->identity.private_path;
    if (!process->identity.confined || path[0] == '\0') {
        return -2;
    }
    size_t length = 0;
    while (path[length] != '\0') {
        length++;
    }
    if (capacity <= length) {
        return -36;
    }
    if (!paging_user_range_valid(address, length + 1, true, false)) {
        return -14;
    }
    for (size_t i = 0; i <= length; i++) {
        ((char *)address)[i] = path[i];
    }
    return (int64_t)length;
}

static int64_t user_opos_pick_file(struct user_process *process,
                                   uintptr_t address, size_t capacity) {
    if (!process->identity.confined) {
        return -22;
    }
    if (capacity == 0) {
        return -36;
    }
    size_t checked = capacity < USER_FILE_PATH_CAPACITY
        ? capacity : USER_FILE_PATH_CAPACITY;
    if (!paging_user_range_valid(address, checked, true, false)) {
        return -14;
    }
    char path[USER_FILE_PATH_CAPACITY];
    int64_t length = desktop_app_pick_file(process->id, process->name,
                                           &process->identity, path,
                                           sizeof(path));
    if (length < 0) {
        return length;
    }
    if ((size_t)length + 1 > capacity) {
        return -36;
    }
    if (!paging_user_range_valid(address, (size_t)length + 1, true, false)) {
        return -14;
    }
    if (!permission_grant_read_file(&process->identity, path,
                                    (size_t)length)) {
        return -2; /* removed or no longer allowed while the picker ran */
    }
    for (size_t i = 0; i <= (size_t)length; i++) {
        ((char *)address)[i] = path[i];
    }
    return length;
}


/*
 * System updates (ABI 1, added later; older kernels answer -ENOSYS). The
 * kernel checks the signed manifest and every file itself (update.c), so
 * these only need an administrator, not trust in the calling program.
 * Results are >= 0, or -UPDATE_* (update.h; opos.h OPOS_UPDATE_E*).
 */
#define OPOS_SYSCALL_UPDATE_BEGIN (OPOS_SYSCALL_BASE + 0x20)
#define OPOS_SYSCALL_UPDATE_FILE (OPOS_SYSCALL_BASE + 0x21)
#define OPOS_SYSCALL_UPDATE_WRITE (OPOS_SYSCALL_BASE + 0x22)
#define OPOS_SYSCALL_UPDATE_COMMIT (OPOS_SYSCALL_BASE + 0x23)
#define OPOS_SYSCALL_UPDATE_CANCEL (OPOS_SYSCALL_BASE + 0x24)
#define OPOS_SYSCALL_UPDATE_BEGIN_FORCE (OPOS_SYSCALL_BASE + 0x25)
#define OPOS_SYSCALL_UPDATE_BEGIN_OPTIONS (OPOS_SYSCALL_BASE + 0x26)
#define UPDATE_WRITE_MAX (1024 * 1024)

static int64_t user_opos_update(const struct user_process *process,
                                const struct linux_syscall_frame *frame,
                                uint64_t number) {
    bool admin = process->identity.admin && !process->identity.confined;
    enum update_result result = UPDATE_INVALID;
    if (number == OPOS_SYSCALL_UPDATE_BEGIN
        || number == OPOS_SYSCALL_UPDATE_BEGIN_FORCE
        || number == OPOS_SYSCALL_UPDATE_BEGIN_OPTIONS) {
        size_t manifest_length = (size_t)frame->rsi;
        size_t signature_length = (size_t)frame->r10;
        uint32_t options = number == OPOS_SYSCALL_UPDATE_BEGIN_FORCE
            ? UPDATE_OPTION_IGNORE_VERSION
            : number == OPOS_SYSCALL_UPDATE_BEGIN_OPTIONS
            ? (uint32_t)frame->r8 : 0;
        if (manifest_length == 0 || manifest_length > UPDATE_MANIFEST_MAX
            || (signature_length == 0
                && (options & UPDATE_OPTION_FORCE) == 0)
            || signature_length > UPDATE_SIGNATURE_MAX) {
            return -UPDATE_INVALID;
        }
        if ((options & ~UPDATE_OPTION_MASK) != 0) {
            return -UPDATE_INVALID;
        }
        if (!paging_user_range_valid((uintptr_t)frame->rdi, manifest_length,
                                     false, false)
            || (signature_length != 0
                && !paging_user_range_valid((uintptr_t)frame->rdx,
                                            signature_length, false,
                                            false))) {
            return -14;
        }
        size_t count = 0;
        result = update_begin(admin, options,
                              (const uint8_t *)(uintptr_t)frame->rdi,
                              manifest_length,
                              (const uint8_t *)(uintptr_t)frame->rdx,
                              signature_length, &count);
        return result == UPDATE_OK ? (int64_t)count : -(int64_t)result;
    }
    if (number == OPOS_SYSCALL_UPDATE_FILE) {
        if (!paging_user_range_valid((uintptr_t)frame->rsi,
                                     sizeof(struct update_file_info), true,
                                     false)) {
            return -14;
        }
        struct update_file_info info;
        result = update_file((size_t)frame->rdi, &info);
        if (result == UPDATE_OK) {
            *(struct update_file_info *)(uintptr_t)frame->rsi = info;
        }
    } else if (number == OPOS_SYSCALL_UPDATE_WRITE) {
        size_t length = (size_t)frame->r10;
        if (length > UPDATE_WRITE_MAX) {
            return -UPDATE_INVALID;
        }
        if (length != 0
            && !paging_user_range_valid((uintptr_t)frame->rdx, length, false,
                                        false)) {
            return -14;
        }
        result = update_write(admin, (size_t)frame->rdi, frame->rsi,
                              (const uint8_t *)(uintptr_t)frame->rdx, length);
    } else if (number == OPOS_SYSCALL_UPDATE_COMMIT) {
        result = update_commit(admin);
    } else if (number == OPOS_SYSCALL_UPDATE_CANCEL) {
        if (!admin) {
            return -UPDATE_NOT_ADMIN;
        }
        update_cancel();
        result = UPDATE_OK;
    }
    return result == UPDATE_OK ? 0 : -(int64_t)result;
}

/*
 * Packages (ABI 1, added later; older kernels answer -ENOSYS). See
 * docs/packages.md and package.h. The kernel checks every package itself,
 * so the caller is not trusted; it must only be an unconfined program
 * that may read the archive. Results are 0 or -PACKAGE_* (opos.h
 * OPOS_PACKAGE_E*).
 *
 *   check   (path, length, info)           read a package, install nothing
 *   install (path, length, options, info)  PACKAGE_OPTION_*
 *   remove  (id, length, options)          PACKAGE_OPTION_EVERYONE only
 */
#define OPOS_SYSCALL_PACKAGE_CHECK (OPOS_SYSCALL_BASE + 0x30)
#define OPOS_SYSCALL_PACKAGE_INSTALL (OPOS_SYSCALL_BASE + 0x31)
#define OPOS_SYSCALL_PACKAGE_REMOVE (OPOS_SYSCALL_BASE + 0x32)

/* Copies a user string of length bytes into out (NUL-terminated). */
static bool user_copy_string(uintptr_t address, size_t length, char *out,
                             size_t capacity) {
    if (length == 0 || length >= capacity
        || !paging_user_range_valid(address, length, false, false)) {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        out[i] = ((const char *)address)[i];
        if (out[i] == '\0') {
            return false;
        }
    }
    out[length] = '\0';
    return true;
}

/* opos_save_file(name, name_length, path, capacity): Files asks where to
   save, suggesting name. The program may then create, write and read
   that one file (permission_grant_write_file). */
static int64_t user_opos_save_file(struct user_process *process,
                                   const struct linux_syscall_frame *frame) {
    if (!process->identity.confined) {
        return -22;
    }
    /* A name, or a full path to start in that folder. */
    char suggested[USER_FILE_PATH_CAPACITY];
    size_t name_length = (size_t)frame->rsi;
    if (name_length == 0) {
        suggested[0] = '\0';
    } else if (!user_copy_string((uintptr_t)frame->rdi, name_length,
                                 suggested, sizeof(suggested))) {
        return -22;
    }
    uintptr_t address = (uintptr_t)frame->rdx;
    size_t capacity = (size_t)frame->r10;
    if (capacity == 0) {
        return -36;
    }
    size_t checked = capacity < USER_FILE_PATH_CAPACITY
        ? capacity : USER_FILE_PATH_CAPACITY;
    if (!paging_user_range_valid(address, checked, true, false)) {
        return -14;
    }
    char path[USER_FILE_PATH_CAPACITY];
    int64_t length = desktop_app_save_file(process->id, process->name,
                                           &process->identity, suggested,
                                           path, sizeof(path));
    if (length < 0) {
        return length;
    }
    if ((size_t)length + 1 > capacity) {
        return -36;
    }
    if (!paging_user_range_valid(address, (size_t)length + 1, true, false)) {
        return -14;
    }
    if (!permission_grant_write_file(&process->identity, path,
                                     (size_t)length)) {
        return -13; /* no longer allowed while the picker ran */
    }
    for (size_t i = 0; i <= (size_t)length; i++) {
        ((char *)address)[i] = path[i];
    }
    return length;
}

static int64_t user_opos_package(const struct user_process *process,
                                 const struct linux_syscall_frame *frame,
                                 uint64_t number) {
    if (process->identity.confined) {
        return -(int64_t)PACKAGE_NOT_ALLOWED;
    }
    size_t account = process->identity.account;
    bool admin = process->identity.admin;
    if (number == OPOS_SYSCALL_PACKAGE_REMOVE) {
        char id[PACKAGE_ID_MAX + 1];
        uint32_t options = (uint32_t)frame->rdx;
        if ((options & ~PACKAGE_REMOVE_OPTION_MASK) != 0
            || !user_copy_string((uintptr_t)frame->rdi, (size_t)frame->rsi,
                                 id, sizeof(id))) {
            return -(int64_t)PACKAGE_INVALID;
        }
        enum package_result result = package_remove(
            id, (size_t)frame->rsi, account, admin, options);
        return result == PACKAGE_OK ? 0 : -(int64_t)result;
    }
    bool install = number == OPOS_SYSCALL_PACKAGE_INSTALL;
    uintptr_t info_address = (uintptr_t)(install ? frame->r10 : frame->rdx);
    uint32_t options = install ? (uint32_t)frame->rdx : 0;
    char raw[USER_FILE_PATH_CAPACITY];
    char path[USER_FILE_PATH_CAPACITY];
    if (!user_copy_string((uintptr_t)frame->rdi, (size_t)frame->rsi, raw,
                          sizeof(raw))) {
        return -(int64_t)PACKAGE_INVALID;
    }
    size_t path_length = permission_canonicalize(raw, (size_t)frame->rsi,
                                                 path, sizeof(path));
    if (path_length == 0) {
        return -(int64_t)PACKAGE_INVALID;
    }
    if (!permission_program_allows(&process->identity, path, path_length,
                                   PERMISSION_READ)) {
        return -(int64_t)PACKAGE_NOT_FOUND;
    }
    if (info_address != 0
        && !paging_user_range_valid(info_address, sizeof(struct package_info),
                                    true, false)) {
        return -14;
    }
    struct package_info info = {0};
    info.size = sizeof(info);
    if (info_address != 0
        && ((const struct package_info *)info_address)->size < sizeof(info)) {
        return -(int64_t)PACKAGE_INVALID;
    }
    /* From the Store: r8 points at struct opos_package_index. The index
       and signature are copied, so the program cannot change them while
       the kernel checks them. */
    static char store_index[PACKAGE_INDEX_MAX];
    static uint8_t store_signature[PACKAGE_SIGNATURE_MAX];
    size_t index_size = 0;
    size_t signature_size = 0;
    if (install && (options & PACKAGE_OPTION_STORE) != 0) {
        uintptr_t source = (uintptr_t)frame->r8;
        if (!paging_user_range_valid(source, 32, false, false)) {
            return -14;
        }
        const uint64_t *fields = (const uint64_t *)source;
        uintptr_t index_address = (uintptr_t)fields[0];
        index_size = (size_t)fields[1];
        uintptr_t signature_address = (uintptr_t)fields[2];
        signature_size = (size_t)fields[3];
        if (index_size == 0 || index_size > sizeof(store_index)
            || signature_size == 0
            || signature_size > sizeof(store_signature)) {
            return -(int64_t)PACKAGE_INVALID;
        }
        if (!paging_user_range_valid(index_address, index_size, false, false)
            || !paging_user_range_valid(signature_address, signature_size,
                                        false, false)) {
            return -14;
        }
        for (size_t i = 0; i < index_size; i++) {
            store_index[i] = ((const char *)index_address)[i];
        }
        for (size_t i = 0; i < signature_size; i++) {
            store_signature[i] = ((const uint8_t *)signature_address)[i];
        }
    }
    enum package_result result = install
        ? package_install(path, path_length, account, admin, options,
                          store_index, index_size, store_signature,
                          signature_size, &info)
        : package_check(path, path_length, account, &info);
    if (info_address != 0) {
        *(struct package_info *)info_address = info;
    }
    return result == PACKAGE_OK ? 0 : -(int64_t)result;
}

/*
 * Sound (docs/sound.md): streams of 48 kHz, 16-bit stereo frames, mixed by
 * kernel/sound.c. Writing blocks until every frame is queued.
 */
#define OPOS_SYSCALL_SOUND_OPEN (OPOS_SYSCALL_BASE + 0x40)
#define OPOS_SYSCALL_SOUND_WRITE (OPOS_SYSCALL_BASE + 0x41)
#define OPOS_SYSCALL_SOUND_QUEUED (OPOS_SYSCALL_BASE + 0x42)
#define OPOS_SYSCALL_SOUND_CLOSE (OPOS_SYSCALL_BASE + 0x43)
#define OPOS_SOUND_WRITE_MAX (1u << 20)

static uint8_t user_sound_wait;

static int64_t user_opos_sound(struct user_process *process,
                               const struct linux_syscall_frame *frame) {
    uint64_t number = frame->rax;
    int64_t handle = (int64_t)frame->rdi;
    if (number == OPOS_SYSCALL_SOUND_OPEN) {
        return frame->rdi > SOUND_STREAM_MAX_FRAMES ? -22
            : sound_open(process->id, (uint32_t)frame->rdi);
    }
    if (number == OPOS_SYSCALL_SOUND_QUEUED) {
        return sound_queued(process->id, handle);
    }
    if (number == OPOS_SYSCALL_SOUND_CLOSE) {
        return sound_close(process->id, handle);
    }
    uintptr_t address = (uintptr_t)frame->rsi;
    uint64_t frames = frame->rdx;
    if (frames > OPOS_SOUND_WRITE_MAX || (address & 1) != 0) {
        return -22;
    }
    uint64_t done = 0;
    while (done < frames) {
        if (user_current_killed()) {
            break;
        }
        /* Checked each time: another thread may unmap it while this one
           waits. */
        uintptr_t at = address + (uintptr_t)done * 4;
        if (!paging_user_range_valid(at, (size_t)(frames - done) * 4, false,
                                     false)) {
            return done != 0 ? (int64_t)done : -14;
        }
        int64_t queued = sound_queue(process->id, handle,
                                     (const int16_t *)at,
                                     (uint32_t)(frames - done));
        if (queued < 0) {
            return done != 0 ? (int64_t)done : queued;
        }
        done += (uint64_t)queued;
        if (done < frames) {
            /* The timer drains the stream; look again next tick. */
            (void)scheduler_block_current_until_locked(&user_sound_wait,
                                                       timer_ticks() + 1);
        }
    }
    return (int64_t)done;
}

/*
 * Notifications (docs/notifications.md, step 4): notify(title, title
 * length, body, body length) posts one under the program's name. It needs
 * the notifications capability (asked for on first use) and is limited to
 * OPOS_NOTIFY_PER_MINUTE per program: per executable (its SHA-256) when
 * known, else per process name, so a script that starts it in a loop is
 * limited too.
 */
#define OPOS_SYSCALL_NOTIFY (OPOS_SYSCALL_BASE + 0x50)
#define OPOS_NOTIFY_PER_MINUTE 10u
#define OPOS_NOTIFY_RATE_SLOTS 16u

static struct {
    bool used;
    uint8_t key[33]; /* 'H' + SHA-256, or 'N' + the process name */
    uint64_t since;  /* timer tick the minute started */
    uint32_t count;
} user_notify_rate[OPOS_NOTIFY_RATE_SLOTS];

/* False when the program already posted its share this minute. */
static bool user_notify_rate_take(const struct user_process *process) {
    uint8_t key[33] = {0};
    if (process->identity.program_known) {
        key[0] = 'H';
        for (size_t i = 0; i < 32; i++) {
            key[1 + i] = process->identity.program[i];
        }
    } else {
        key[0] = 'N';
        for (size_t i = 0; i < 31 && process->name[i] != '\0'; i++) {
            key[1 + i] = (uint8_t)process->name[i];
        }
    }
    uint64_t now = timer_ticks();
    size_t slot = OPOS_NOTIFY_RATE_SLOTS;
    size_t oldest = 0;
    for (size_t i = 0; i < OPOS_NOTIFY_RATE_SLOTS && slot == OPOS_NOTIFY_RATE_SLOTS;
         i++) {
        bool same = user_notify_rate[i].used;
        for (size_t b = 0; same && b < sizeof(key); b++) {
            same = user_notify_rate[i].key[b] == key[b];
        }
        if (same) {
            slot = i;
        } else if (!user_notify_rate[i].used
                   || (user_notify_rate[oldest].used
                       && user_notify_rate[i].since
                              < user_notify_rate[oldest].since)) {
            oldest = i;
        }
    }
    if (slot == OPOS_NOTIFY_RATE_SLOTS) {
        slot = oldest;
        user_notify_rate[slot].used = true;
        for (size_t b = 0; b < sizeof(key); b++) {
            user_notify_rate[slot].key[b] = key[b];
        }
        user_notify_rate[slot].since = now;
        user_notify_rate[slot].count = 0;
    }
    if (now - user_notify_rate[slot].since >= 60u * 100u) {
        user_notify_rate[slot].since = now;
        user_notify_rate[slot].count = 0;
    }
    if (user_notify_rate[slot].count >= OPOS_NOTIFY_PER_MINUTE) {
        return false;
    }
    user_notify_rate[slot].count++;
    return true;
}

/* Copies a user string of length bytes (cut to fit) into out. */
static bool user_copy_text(uintptr_t address, size_t length, char *out,
                           size_t capacity) {
    if (length >= capacity) {
        length = capacity - 1;
    }
    if (length != 0
        && !paging_user_range_valid(address, length, false, false)) {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        out[i] = ((const char *)address)[i];
    }
    out[length] = '\0';
    return true;
}

static int64_t user_opos_notify(struct user_process *process,
                                const struct linux_syscall_frame *frame) {
    char title[NOTIFY_TITLE_MAX];
    char body[NOTIFY_BODY_MAX];
    if (!user_copy_text((uintptr_t)frame->rdi, (size_t)frame->rsi, title,
                        sizeof(title))
        || !user_copy_text((uintptr_t)frame->rdx, (size_t)frame->r10, body,
                           sizeof(body))) {
        return -14;
    }
    if (title[0] == '\0') {
        return -22;
    }
    if (!user_capability_allowed(process, PERMISSION_CAP_NOTIFY)) {
        return -13;
    }
    if (!user_notify_rate_take(process)) {
        return -11;
    }
    char source[NOTIFY_SOURCE_MAX];
    user_program_label(process, source, sizeof(source));
    uint32_t id = notify_post(source, title, body);
    return id != 0 ? (int64_t)id : -22;
}

/*
 * Windows (ABI 1): one window per program, shown by the desktop. See
 * desktop_app_window_* in desktop.c and sdk/include/opos.h.
 */
#define OPOS_SYSCALL_WINDOW_CREATE (OPOS_SYSCALL_BASE + 0x10)
#define OPOS_SYSCALL_WINDOW_PRESENT (OPOS_SYSCALL_BASE + 0x11)
#define OPOS_SYSCALL_WINDOW_EVENT (OPOS_SYSCALL_BASE + 0x12)
#define OPOS_SYSCALL_WINDOW_SIZE (OPOS_SYSCALL_BASE + 0x13)
#define OPOS_SYSCALL_CLIPBOARD_SET (OPOS_SYSCALL_BASE + 0x14)
#define OPOS_SYSCALL_CLIPBOARD_GET (OPOS_SYSCALL_BASE + 0x15)
#define OPOS_SYSCALL_WINDOW_OPTIONS (OPOS_SYSCALL_BASE + 0x16)
#define OPOS_SYSCALL_SCREEN_SIZE (OPOS_SYSCALL_BASE + 0x17)
#define OPOS_SYSCALL_WINDOW_RESIZE (OPOS_SYSCALL_BASE + 0x18)
#define OPOS_SYSCALL_WINDOW_TITLE (OPOS_SYSCALL_BASE + 0x19)
#define OPOS_CLIPBOARD_MAX (64 * 1024)
#define OPOS_WINDOW_TITLE_MAX 64
#define OPOS_WINDOW_PIXELS_MAX 4096

/* Returns true when the process must end (frame->rax holds the status). */
static bool user_opos_window(struct user_process *process,
                             struct linux_syscall_frame *frame) {
    uint64_t number = frame->rax;
    int64_t result = -22;
    if (number == OPOS_SYSCALL_WINDOW_CREATE) {
        uintptr_t title_address = (uintptr_t)frame->rdi;
        size_t title_length = (size_t)frame->rsi;
        char title[OPOS_WINDOW_TITLE_MAX];
        if (title_length > sizeof(title)) {
            title_length = sizeof(title);
        }
        if (!paging_user_range_valid(title_address, title_length, false,
                                     false)) {
            result = -14;
        } else if (frame->rdx > 0xffffffffULL || frame->r10 > 0xffffffffULL) {
            result = -22;
        } else {
            for (size_t i = 0; i < title_length; i++) {
                title[i] = ((const char *)title_address)[i];
            }
            result = desktop_app_window_create(
                process->id, title, title_length, (uint32_t)frame->rdx,
                (uint32_t)frame->r10);
        }
    } else if (number == OPOS_SYSCALL_WINDOW_PRESENT) {
        uintptr_t pixels = (uintptr_t)frame->rdi;
        uint64_t width = frame->rsi;
        uint64_t height = frame->rdx;
        uint64_t stride = frame->r10;
        if (width == 0 || height == 0 || width > OPOS_WINDOW_PIXELS_MAX
            || height > OPOS_WINDOW_PIXELS_MAX || stride < width
            || stride > OPOS_WINDOW_PIXELS_MAX) {
            result = -22;
        } else if ((pixels & 3) != 0
                   || !paging_user_range_valid(
                          pixels, ((height - 1) * stride + width) * 4,
                          false, false)) {
            result = -14;
        } else {
            /* Interrupts stay off: nothing can unmap the pixels while they
               are copied. */
            result = desktop_app_window_present(
                process->id, (const uint32_t *)pixels, (uint32_t)width,
                (uint32_t)height, (uint32_t)stride);
        }
    } else if (number == OPOS_SYSCALL_WINDOW_EVENT) {
        uintptr_t address = (uintptr_t)frame->rdi;
        struct desktop_app_event event = {0};
        bool terminate = false;
        if (!paging_user_range_valid(address, sizeof(event), true, false)) {
            result = -14;
        } else {
            result = desktop_app_window_event(process->id, &event,
                                              (int64_t)frame->rsi,
                                              &terminate);
            if (terminate) {
                frame->rax = 128 + 9; /* as if killed */
                return true;
            }
            /* The desktop ran meanwhile; the memory may be gone. */
            if (result > 0) {
                if (paging_user_range_valid(address, sizeof(event), true,
                                            false)) {
                    *(struct desktop_app_event *)address = event;
                } else {
                    result = -14;
                }
            }
        }
    } else if (number == OPOS_SYSCALL_WINDOW_OPTIONS) {
        result = frame->rdi > 0xffffffffULL ? -22
            : desktop_app_window_options(process->id, (uint32_t)frame->rdi);
    } else if (number == OPOS_SYSCALL_WINDOW_SIZE) {
        uint64_t size = desktop_app_window_size(process->id);
        result = size == 0 ? -9 : (int64_t)size;
    } else if (number == OPOS_SYSCALL_SCREEN_SIZE) {
        uint64_t size = desktop_screen_size();
        result = size == 0 ? -19 : (int64_t)size;
    } else if (number == OPOS_SYSCALL_WINDOW_RESIZE) {
        result = frame->rdi > 0xffffffffULL || frame->rsi > 0xffffffffULL
            ? -22
            : desktop_app_window_resize(process->id, (uint32_t)frame->rdi,
                                        (uint32_t)frame->rsi);
    } else if (number == OPOS_SYSCALL_WINDOW_TITLE) {
        uintptr_t title_address = (uintptr_t)frame->rdi;
        size_t title_length = (size_t)frame->rsi;
        char title[OPOS_WINDOW_TITLE_MAX];
        if (title_length > sizeof(title)) {
            title_length = sizeof(title);
        }
        if (!paging_user_range_valid(title_address, title_length, false,
                                     false)) {
            result = -14;
        } else {
            for (size_t i = 0; i < title_length; i++) {
                title[i] = ((const char *)title_address)[i];
            }
            result = desktop_app_window_title(process->id, title,
                                              title_length);
        }
    } else if (number == OPOS_SYSCALL_CLIPBOARD_SET) {
        uintptr_t address = (uintptr_t)frame->rdi;
        size_t length = (size_t)frame->rsi;
        if (length > OPOS_CLIPBOARD_MAX) {
            length = OPOS_CLIPBOARD_MAX;
        }
        if (!user_capability_allowed(process,
                                     PERMISSION_CAP_CLIPBOARD_WRITE)) {
            result = -13;
        } else if (length != 0
                   && !paging_user_range_valid(address, length, false,
                                               false)) {
            result = -14;
        } else {
            desktop_clipboard_set((const char *)address, length);
            result = (int64_t)length;
        }
    } else if (number == OPOS_SYSCALL_CLIPBOARD_GET) {
        uintptr_t address = (uintptr_t)frame->rdi;
        size_t capacity = (size_t)frame->rsi;
        if (capacity > OPOS_CLIPBOARD_MAX) {
            capacity = OPOS_CLIPBOARD_MAX;
        }
        if (!user_capability_allowed(process,
                                     PERMISSION_CAP_CLIPBOARD_READ)) {
            result = -13;
        } else if (capacity != 0
                   && !paging_user_range_valid(address, capacity, true,
                                               false)) {
            /* Checked after the prompt: the memory may have changed. */
            result = -14;
        } else {
            result = (int64_t)desktop_clipboard_get((char *)address, capacity);
        }
    } else {
        result = -38;
    }
    frame->rax = (uint64_t)result;
    return false;
}

/* ------------------------------------------------------------- sockets */

/*
 * Linux socket calls for AF_INET stream (TCP) and datagram (UDP) sockets
 * on top of net.c. Kernel code is not preempted, so the net.c calls here
 * cannot interleave with the desktop's net_poll. Blocking calls poll the
 * network themselves and sleep a tick at a time; a kill (scheduler
 * interrupt) ends them with EINTR.
 */
#define LINUX_AF_UNSPEC 0
#define LINUX_AF_UNIX 1
#define LINUX_AF_INET 2
#define LINUX_SOCK_STREAM 1
#define LINUX_SOCK_DGRAM 2
#define LINUX_SOCK_NONBLOCK 0x800
#define LINUX_SOCK_CLOEXEC 0x80000
#define LINUX_MSG_PEEK 0x2
#define LINUX_MSG_DONTWAIT 0x40
#define LINUX_SOL_SOCKET 1
#define LINUX_SO_TYPE 3
#define LINUX_SO_ERROR 4
#define LINUX_POLLIN 0x001
#define LINUX_POLLPRI 0x002
#define LINUX_POLLOUT 0x004
#define LINUX_POLLERR 0x008
#define LINUX_POLLHUP 0x010
#define LINUX_POLLNVAL 0x020
/* As Linux: up to RLIMIT_NOFILE entries (wineserver polls all its clients). */
#define USER_POLL_MAX USER_DESCRIPTOR_CAPACITY
#define USER_UDP_MAX 1472

enum user_socket_state {
    USER_SOCKET_NEW,
    USER_SOCKET_CONNECTING,
    USER_SOCKET_CONNECTED,
    USER_SOCKET_LISTENING,
};

/* One tick of waiting, or less: pipe and AF_UNIX changes wake it
   (user_poll_wake). false when the process is being killed. */

static bool user_socket_wait(void) {
    net_poll();
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    bool woke = scheduler_block_current_until_locked(&user_socket_event,
                                                     timer_ticks() + 1);
    if ((flags & (1u << 9)) != 0) {
        __asm__ volatile ("sti" : : : "memory");
    }
    return woke;
}

static int64_t user_read_sockaddr(uintptr_t address, uint64_t length,
                                  uint8_t ip[4], uint16_t *port,
                                  uint16_t *family) {
    if (address == 0) {
        return -14;
    }
    if (length < 2 || !paging_user_range_valid(address, 2, false, false)) {
        return length < 2 ? -22 : -14;
    }
    const uint8_t *bytes = (const uint8_t *)address;
    *family = (uint16_t)(bytes[0] | bytes[1] << 8);
    if (*family == LINUX_AF_UNSPEC) {
        return 0;
    }
    if (*family != LINUX_AF_INET) {
        return -97;
    }
    if (length < 16) {
        return -22;
    }
    if (!paging_user_range_valid(address, 16, false, false)) {
        return -14;
    }
    *port = (uint16_t)(bytes[2] << 8 | bytes[3]);
    for (int i = 0; i < 4; i++) {
        ip[i] = bytes[4 + i];
    }
    return 0;
}

/* Fills a sockaddr_in and its length (both may be 0 = not wanted). */
static int64_t user_write_sockaddr(uintptr_t address, uintptr_t length_address,
                                   const uint8_t ip[4], uint16_t port) {
    if (address == 0 || length_address == 0) {
        return 0;
    }
    if (!paging_user_range_valid(length_address, 4, true, false)) {
        return -14;
    }
    uint32_t capacity = *(uint32_t *)length_address;
    uint8_t bytes[16] = {LINUX_AF_INET, 0, (uint8_t)(port >> 8),
                         (uint8_t)port, ip[0], ip[1], ip[2], ip[3]};
    uint32_t length = capacity < 16 ? capacity : 16;
    if (length != 0 && !paging_user_range_valid(address, length, true, false)) {
        return -14;
    }
    for (uint32_t i = 0; i < length; i++) {
        ((uint8_t *)address)[i] = bytes[i];
    }
    *(uint32_t *)length_address = 16;
    return 0;
}

static struct user_file_descriptor *user_socket_file(
    struct user_process *process, uint64_t descriptor, int64_t *error) {
    struct user_file_descriptor *file = user_file_descriptor(process,
                                                             descriptor);
    if (file == NULL) {
        *error = -9;
        return NULL;
    }
    if (file->kind != USER_OPEN_FILE_SOCKET) {
        *error = -88; /* ENOTSOCK */
        return NULL;
    }
    return file;
}

/* Gives a new open file a descriptor; -24 when either table is full. */
static int64_t user_install_file(struct user_process *process,
                                 const struct user_file_descriptor *file,
                                 bool close_on_exec) {
    size_t descriptor = USER_FIRST_FILE_DESCRIPTOR;
    while (descriptor < USER_DESCRIPTOR_CAPACITY
           && process->descriptors[descriptor].used) {
        descriptor++;
    }
    size_t slot = 0;
    while (slot < USER_OPEN_FILE_CAPACITY && open_files[slot].used) {
        slot++;
    }
    if (descriptor == USER_DESCRIPTOR_CAPACITY
        || slot == USER_OPEN_FILE_CAPACITY) {
        return -24;
    }
    open_files[slot] = *file;
    open_files[slot].used = true;
    open_files[slot].references = 1;
    process->descriptors[descriptor] = (struct user_descriptor){
        .used = true,
        .close_on_exec = close_on_exec,
        .file_slot = (uint16_t)slot,
    };
    return (int64_t)descriptor;
}

static void user_unix_release(struct user_file_descriptor *file);

static void user_socket_release(struct user_file_descriptor *file) {
    if (file->socket_family == LINUX_AF_UNIX) {
        user_unix_release(file);
        return;
    }
    if (file->socket_handle < 0) {
        return;
    }
    if (file->socket_type == LINUX_SOCK_DGRAM) {
        net_udp_close(file->socket_handle);
    } else if (file->socket_state == USER_SOCKET_LISTENING) {
        net_tcp_unlisten(file->socket_handle);
    } else {
        net_tcp_close(file->socket_handle);
    }
    file->socket_handle = -1;
}

/* A UDP socket gets its port on first use when it was never bound. */
static int64_t user_udp_ready(struct user_file_descriptor *file) {
    if (file->socket_handle >= 0) {
        return 0;
    }
    int id = net_udp_open(0);
    if (id < 0) {
        return id;
    }
    file->socket_handle = id;
    return 0;
}

/* Settles a pending connect: 0 connected, -115 still going, or the
   error (the socket is then unconnected again). */
static int64_t user_tcp_settle(struct user_file_descriptor *file) {
    if (file->socket_state != USER_SOCKET_CONNECTING) {
        return 0;
    }
    enum net_tcp_status status = net_tcp_status(file->socket_handle);
    if (status == NET_TCP_CONNECTING) {
        return -115;
    }
    if (status == NET_TCP_FAILED) {
        int error = net_tcp_error(file->socket_handle);
        net_tcp_close(file->socket_handle);
        file->socket_handle = -1;
        file->socket_state = USER_SOCKET_NEW;
        file->socket_error = error != 0 ? error : -111;
        return file->socket_error;
    }
    file->socket_state = USER_SOCKET_CONNECTED;
    return 0;
}

/*
 * AF_UNIX stream sockets (Wine's wineserver and its clients). A
 * connection is two pipes, one each way: an open file holds the reader
 * of its receive pipe and the writer of its send pipe. Names that bind
 * gives live in a table, not on the disk (FAT has no socket files):
 * stat reports them as sockets and unlink removes them. SCM_RIGHTS
 * files ride in their pipe's queue, each with the stream position of
 * its message's first byte; a read stops before the next such message,
 * so they arrive with the right bytes. Datagram and seqpacket sockets,
 * abstract names and credentials are not implemented.
 */
#define LINUX_POLLRDHUP 0x2000
#define LINUX_SCM_RIGHTS 1
#define LINUX_MSG_CTRUNC 0x8
#define LINUX_MSG_CMSG_CLOEXEC 0x40000000
#define USER_UNIX_LISTENERS 16
#define USER_UNIX_BACKLOG 8

struct user_unix_listener {
    bool used;
    bool listening;
    uint8_t pending_count;
    /* Accepted ends waiting: their receive and send pipe. */
    uint16_t pending[USER_UNIX_BACKLOG][2];
    size_t path_length; /* 0: the name was unlinked */
    char path[USER_FILE_PATH_CAPACITY];
};

static struct user_unix_listener unix_listeners[USER_UNIX_LISTENERS];

/* Drops one reference to an open file that no descriptor names. */
static void user_release_file_slot(uint16_t slot) {
    struct user_file_descriptor *file = &open_files[slot];
    if (slot >= USER_OPEN_FILE_CAPACITY || !file->used
        || file->references == 0) {
        return;
    }
    if (file->references == 1) {
        (void)user_close_open_file(file);
    }
    file->references--;
    if (file->references == 0) {
        *file = (struct user_file_descriptor){0};
    }
}

static void user_unix_release_rights(const struct user_pipe_rights *rights) {
    for (uint8_t i = 0; i < rights->count; i++) {
        user_release_file_slot(rights->slots[i]);
    }
}

/* Drops the reader or writer of a pipe; the last one frees it and the
   files still in flight in it. */
static void user_unix_pipe_put(uint16_t slot, bool reader) {
    if (slot >= USER_PIPE_CAPACITY || !pipes[slot].used) {
        return;
    }
    struct user_pipe *pipe = &pipes[slot];
    if (reader && pipe->readers != 0) {
        pipe->readers--;
    } else if (!reader && pipe->writers != 0) {
        pipe->writers--;
    }
    scheduler_wake_event(pipe);
    user_poll_wake();
    if (pipe->readers != 0 || pipe->writers != 0) {
        return;
    }
    uint8_t count = pipe->rights_count;
    struct user_pipe_rights rights[USER_PIPE_RIGHTS];
    for (uint8_t i = 0; i < count; i++) {
        rights[i] = pipe->rights[i];
    }
    *pipe = (struct user_pipe){0};
    for (uint8_t i = 0; i < count; i++) {
        user_unix_release_rights(&rights[i]);
    }
}

/* Drops one end of a connection: its receive and send pipe. */
static void user_unix_drop_end(uint16_t receive, uint16_t send) {
    user_unix_pipe_put(receive, true);
    user_unix_pipe_put(send, false);
}

/* Two new pipes, each with one reader and one writer: one end of the
   connection receives on first and sends on second, the other end the
   other way round. */
static bool user_unix_pipes(uint16_t *first, uint16_t *second) {
    uint16_t found[2];
    size_t count = 0;
    for (size_t i = 0; i < USER_PIPE_CAPACITY && count < 2; i++) {
        if (!pipes[i].used) {
            found[count++] = (uint16_t)i;
        }
    }
    if (count < 2) {
        return false;
    }
    for (size_t i = 0; i < 2; i++) {
        pipes[found[i]] = (struct user_pipe){0};
        pipes[found[i]].used = true;
        pipes[found[i]].readers = 1;
        pipes[found[i]].writers = 1;
    }
    *first = found[0];
    *second = found[1];
    return true;
}

static int64_t user_unix_install(struct user_process *process,
                                 uint16_t receive, uint16_t send,
                                 uint64_t flags) {
    struct user_file_descriptor file = {
        .kind = USER_OPEN_FILE_SOCKET,
        .readable = true,
        .writable = true,
        .nonblocking = (flags & LINUX_SOCK_NONBLOCK) != 0,
        .socket_type = LINUX_SOCK_STREAM,
        .socket_state = USER_SOCKET_CONNECTED,
        .socket_handle = -1,
        .socket_family = LINUX_AF_UNIX,
        .pipe_slot = receive,
        .pipe_send_slot = send,
    };
    return user_install_file(process, &file,
                             (flags & LINUX_SOCK_CLOEXEC) != 0);
}

/* Gives an open file that already counts this reference a descriptor. */
static int64_t user_install_slot(struct user_process *process, uint16_t slot,
                                 bool close_on_exec) {
    for (size_t descriptor = USER_FIRST_FILE_DESCRIPTOR;
         descriptor < USER_DESCRIPTOR_CAPACITY; descriptor++) {
        if (!process->descriptors[descriptor].used) {
            process->descriptors[descriptor] = (struct user_descriptor){
                .used = true,
                .close_on_exec = close_on_exec,
                .file_slot = slot,
            };
            return (int64_t)descriptor;
        }
    }
    return -24;
}

static int64_t user_unix_socket(struct user_process *process, uint64_t type,
                                uint64_t protocol) {
    if ((type & 0xff) != LINUX_SOCK_STREAM
        || (type & ~(0xffull | LINUX_SOCK_NONBLOCK | LINUX_SOCK_CLOEXEC))
               != 0) {
        return -94; /* ESOCKTNOSUPPORT */
    }
    if (protocol != 0) {
        return -93;
    }
    struct user_file_descriptor file = {
        .kind = USER_OPEN_FILE_SOCKET,
        .readable = true,
        .writable = true,
        .nonblocking = (type & LINUX_SOCK_NONBLOCK) != 0,
        .socket_type = LINUX_SOCK_STREAM,
        .socket_state = USER_SOCKET_NEW,
        .socket_handle = -1,
        .socket_family = LINUX_AF_UNIX,
    };
    return user_install_file(process, &file,
                             (type & LINUX_SOCK_CLOEXEC) != 0);
}

static int64_t user_linux_socketpair(struct user_process *process,
                                     uint64_t domain, uint64_t type,
                                     uint64_t protocol, uintptr_t pair) {
    if (domain != LINUX_AF_UNIX) {
        return -97;
    }
    if ((type & 0xff) != LINUX_SOCK_STREAM
        || (type & ~(0xffull | LINUX_SOCK_NONBLOCK | LINUX_SOCK_CLOEXEC))
               != 0) {
        return -94;
    }
    if (protocol != 0) {
        return -93;
    }
    if (!paging_user_range_valid(pair, 2 * sizeof(int32_t), true, false)) {
        return -14;
    }
    uint16_t first;
    uint16_t second;
    if (!user_unix_pipes(&first, &second)) {
        return -23; /* ENFILE */
    }
    int64_t a = user_unix_install(process, first, second, type);
    if (a < 0) {
        user_unix_drop_end(first, second);
        user_unix_drop_end(second, first);
        return a;
    }
    int64_t b = user_unix_install(process, second, first, type);
    if (b < 0) {
        (void)user_close_descriptor(process, (uint64_t)a);
        user_unix_drop_end(second, first);
        return b;
    }
    ((int32_t *)pair)[0] = (int32_t)a;
    ((int32_t *)pair)[1] = (int32_t)b;
    return 0;
}

static void user_unix_release(struct user_file_descriptor *file) {
    if (file->unix_listener != 0) {
        struct user_unix_listener *listener =
            &unix_listeners[file->unix_listener - 1];
        for (uint8_t i = 0; i < listener->pending_count; i++) {
            user_unix_drop_end(listener->pending[i][0],
                               listener->pending[i][1]);
        }
        scheduler_wake_event(listener);
        user_poll_wake();
        *listener = (struct user_unix_listener){0};
        file->unix_listener = 0;
    }
    if (file->socket_state == USER_SOCKET_CONNECTED) {
        user_unix_pipe_put(file->pipe_slot, true);
        if (!file->socket_write_shut) {
            user_unix_pipe_put(file->pipe_send_slot, false);
        }
    }
    file->socket_state = USER_SOCKET_NEW;
}

static struct user_unix_listener *user_unix_find(const char *path,
                                                 size_t length) {
    for (size_t i = 0; i < USER_UNIX_LISTENERS && length != 0; i++) {
        struct user_unix_listener *listener = &unix_listeners[i];
        if (listener->used && listener->path_length == length
            && user_path_prefix_equal(path, length, listener->path,
                                      length)) {
            return listener;
        }
    }
    return NULL;
}

/* stat of a bound name: 0, or -2 when no socket has that name. */
static int64_t user_unix_stat(const char *path, size_t length,
                              struct linux_stat *stat) {
    struct user_unix_listener *listener = user_unix_find(path, length);
    if (listener == NULL) {
        return -2;
    }
    for (size_t i = 0; i < sizeof(*stat); i++) {
        ((uint8_t *)stat)[i] = 0;
    }
    stat->device = 5;
    stat->inode = 500 + (uint64_t)(listener - unix_listeners);
    stat->link_count = 1;
    stat->mode = 0140000 | 0755; /* S_IFSOCK */
    stat->block_size = 4096;
    return 0;
}

static bool user_unix_unlink(const char *path, size_t length) {
    struct user_unix_listener *listener = user_unix_find(path, length);
    if (listener == NULL) {
        return false;
    }
    listener->path_length = 0;
    return true;
}

/* The path in a sockaddr_un: sun_path must hold a NUL. */
static int64_t user_unix_path(struct user_process *process,
                              uintptr_t address, uint64_t length,
                              char path[], size_t *path_length) {
    if (address == 0) {
        return -14;
    }
    if (length <= 2 || length > 110) {
        return -22;
    }
    if (!paging_user_range_valid(address, length, false, false)) {
        return -14;
    }
    const uint8_t *bytes = (const uint8_t *)address;
    if ((bytes[0] | bytes[1] << 8) != LINUX_AF_UNIX) {
        return -97;
    }
    bool terminated = false;
    for (uint64_t i = 2; i < length && !terminated; i++) {
        terminated = bytes[i] == 0;
    }
    if (bytes[2] == 0 || !terminated) {
        return -22; /* abstract names are not implemented */
    }
    return user_resolve_file_path(process, LINUX_AT_FDCWD, address + 2,
                                  path, path_length);
}

static int64_t user_unix_bind(struct user_process *process,
                              uint64_t descriptor,
                              struct user_file_descriptor *file,
                              uintptr_t address, uint64_t length) {
    char path[USER_FILE_PATH_CAPACITY];
    size_t path_length;
    int64_t error = user_unix_path(process, address, length, path,
                                   &path_length);
    if (error != 0) {
        return error;
    }
    if (file->socket_state != USER_SOCKET_NEW || file->unix_listener != 0) {
        return -22;
    }
    if (!user_path_allowed(process, path, path_length, PERMISSION_WRITE)) {
        return -13;
    }
    struct vfs_metadata metadata;
    if (user_unix_find(path, path_length) != NULL
        || vfs_stat(path, path_length, &metadata)) {
        return -98; /* EADDRINUSE */
    }
    for (size_t i = 0; i < USER_UNIX_LISTENERS; i++) {
        struct user_unix_listener *listener = &unix_listeners[i];
        if (listener->used) {
            continue;
        }
        *listener = (struct user_unix_listener){.used = true};
        for (size_t j = 0; j < path_length; j++) {
            listener->path[j] = path[j];
        }
        listener->path_length = path_length;
        file->unix_listener = (uint8_t)(i + 1);
        (void)descriptor;
        return 0;
    }
    return -105; /* ENOBUFS */
}

static int64_t user_unix_listen(struct user_file_descriptor *file) {
    if (file->unix_listener == 0
        || (file->socket_state != USER_SOCKET_NEW
            && file->socket_state != USER_SOCKET_LISTENING)) {
        return -22;
    }
    unix_listeners[file->unix_listener - 1].listening = true;
    file->socket_state = USER_SOCKET_LISTENING;
    return 0;
}

/* Writes an unnamed sockaddr_un (family only) when one is wanted. */
static int64_t user_unix_write_name(uintptr_t address,
                                    uintptr_t length_address) {
    if (address == 0 || length_address == 0) {
        return 0;
    }
    if (!paging_user_range_valid(length_address, 4, true, false)) {
        return -14;
    }
    uint32_t capacity = *(uint32_t *)length_address;
    if (capacity >= 2) {
        if (!paging_user_range_valid(address, 2, true, false)) {
            return -14;
        }
        ((uint8_t *)address)[0] = LINUX_AF_UNIX;
        ((uint8_t *)address)[1] = 0;
    }
    *(uint32_t *)length_address = 2;
    return 0;
}

/* Blocks until the event; false when the process is being killed. */
static bool user_unix_block(void *event) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    bool woke = scheduler_block_current_locked(event);
    if ((flags & (1u << 9)) != 0) {
        __asm__ volatile ("sti" : : : "memory");
    }
    return woke;
}

static int64_t user_unix_accept(struct user_process *process,
                                uint64_t descriptor, uintptr_t address,
                                uintptr_t length_address, uint64_t flags) {
    int64_t error = 0;
    for (;;) {
        struct user_file_descriptor *file =
            user_socket_file(process, descriptor, &error);
        if (file == NULL) {
            return error;
        }
        if (file->unix_listener == 0
            || file->socket_state != USER_SOCKET_LISTENING) {
            return -22;
        }
        struct user_unix_listener *listener =
            &unix_listeners[file->unix_listener - 1];
        if (listener->pending_count != 0) {
            uint16_t receive = listener->pending[0][0];
            uint16_t send = listener->pending[0][1];
            listener->pending_count--;
            for (uint8_t i = 0; i < listener->pending_count; i++) {
                listener->pending[i][0] = listener->pending[i + 1][0];
                listener->pending[i][1] = listener->pending[i + 1][1];
            }
            int64_t accepted = user_unix_install(process, receive, send,
                                                 flags);
            if (accepted < 0) {
                user_unix_drop_end(receive, send);
                return accepted;
            }
            (void)user_unix_write_name(address, length_address);
            return accepted;
        }
        if (file->nonblocking) {
            return -11;
        }
        if (!user_unix_block(listener)) {
            return -4;
        }
    }
}

static int64_t user_unix_connect(struct user_process *process,
                                 struct user_file_descriptor *file,
                                 uintptr_t address, uint64_t length) {
    char path[USER_FILE_PATH_CAPACITY];
    size_t path_length;
    int64_t error = user_unix_path(process, address, length, path,
                                   &path_length);
    if (error != 0) {
        return error;
    }
    if (file->socket_state == USER_SOCKET_CONNECTED) {
        return -106; /* EISCONN */
    }
    if (file->socket_state != USER_SOCKET_NEW) {
        return -22;
    }
    /* Linux asks for write access to the socket file. */
    if (!user_path_allowed(process, path, path_length, PERMISSION_WRITE)) {
        return -13;
    }
    struct user_unix_listener *listener = user_unix_find(path, path_length);
    if (listener == NULL || !listener->listening) {
        struct vfs_metadata metadata;
        return listener != NULL || vfs_stat(path, path_length, &metadata)
            ? -111 : -2; /* ECONNREFUSED, ENOENT */
    }
    if (listener->pending_count == USER_UNIX_BACKLOG) {
        return -11;
    }
    uint16_t receive;
    uint16_t send;
    if (!user_unix_pipes(&receive, &send)) {
        return -105;
    }
    listener->pending[listener->pending_count][0] = send;
    listener->pending[listener->pending_count][1] = receive;
    listener->pending_count++;
    file->pipe_slot = receive;
    file->pipe_send_slot = send;
    file->socket_state = USER_SOCKET_CONNECTED;
    scheduler_wake_event(listener);
    user_poll_wake();
    return 0;
}

/* Sends from user memory (or kernel memory when kernel_buffer); a
   blocking send returns when all of it is in the pipe. */
static int64_t user_unix_send(struct user_process *process,
                              uint64_t descriptor, uintptr_t buffer,
                              size_t length, bool nonblocking,
                              bool kernel_buffer) {
    size_t sent = 0;
    for (;;) {
        int64_t error = 0;
        struct user_file_descriptor *file =
            user_socket_file(process, descriptor, &error);
        if (file == NULL) {
            return sent != 0 ? (int64_t)sent : error;
        }
        if (file->socket_state != USER_SOCKET_CONNECTED) {
            return sent != 0 ? (int64_t)sent : -107;
        }
        struct user_pipe *pipe = &pipes[file->pipe_send_slot];
        if (file->socket_write_shut || pipe->readers == 0) {
            return sent != 0 ? (int64_t)sent : -32; /* EPIPE */
        }
        if (sent == length) {
            return (int64_t)sent;
        }
        size_t space = USER_PIPE_BUFFER_CAPACITY - pipe->size;
        if (space != 0) {
            size_t piece = length - sent < space ? length - sent : space;
            if (!kernel_buffer
                && !paging_user_range_valid(buffer + sent, piece, false,
                                            false)) {
                return sent != 0 ? (int64_t)sent : -14;
            }
            for (size_t i = 0; i < piece; i++) {
                pipe->data[pipe->write_offset] =
                    ((const uint8_t *)buffer)[sent + i];
                pipe->write_offset =
                    (pipe->write_offset + 1) % USER_PIPE_BUFFER_CAPACITY;
            }
            pipe->size += piece;
            pipe->write_total += piece;
            sent += piece;
            scheduler_wake_event(pipe);
            user_poll_wake();
            continue;
        }
        if (nonblocking) {
            return sent != 0 ? (int64_t)sent : -11;
        }
        if (!user_unix_block(pipe)) {
            return sent != 0 ? (int64_t)sent : -4;
        }
    }
}

/* Receives into user memory (or kernel memory when kernel_buffer). The
   files given with the first byte read go to rights, or are closed when
   rights is NULL (as read() does on Linux). */
static int64_t user_unix_receive(struct user_process *process,
                                 uint64_t descriptor, uintptr_t buffer,
                                 size_t length, bool nonblocking,
                                 bool kernel_buffer,
                                 struct user_pipe_rights *rights) {
    for (;;) {
        int64_t error = 0;
        struct user_file_descriptor *file =
            user_socket_file(process, descriptor, &error);
        if (file == NULL) {
            return error;
        }
        if (file->socket_state != USER_SOCKET_CONNECTED) {
            return file->socket_state == USER_SOCKET_LISTENING ? -22 : -107;
        }
        if (file->socket_read_shut || length == 0) {
            return 0;
        }
        struct user_pipe *pipe = &pipes[file->pipe_slot];
        if (pipe->size != 0) {
            if (pipe->rights_count != 0
                && pipe->rights[0].position <= pipe->read_total) {
                pipe->rights_end = pipe->read_total + pipe->rights[0].length;
                if (rights != NULL) {
                    *rights = pipe->rights[0];
                } else {
                    user_unix_release_rights(&pipe->rights[0]);
                }
                pipe->rights_count--;
                for (uint8_t i = 0; i < pipe->rights_count; i++) {
                    pipe->rights[i] = pipe->rights[i + 1];
                }
            }
            size_t piece = length < pipe->size ? length : pipe->size;
            if (pipe->rights_end > pipe->read_total
                && pipe->rights_end - pipe->read_total < piece) {
                piece = (size_t)(pipe->rights_end - pipe->read_total);
            }
            if (pipe->rights_count != 0
                && pipe->rights[0].position - pipe->read_total < piece) {
                piece = (size_t)(pipe->rights[0].position - pipe->read_total);
            }
            if (!kernel_buffer
                && !paging_user_range_valid(buffer, piece, true, false)) {
                return -14;
            }
            for (size_t i = 0; i < piece; i++) {
                ((uint8_t *)buffer)[i] = pipe->data[pipe->read_offset];
                pipe->read_offset =
                    (pipe->read_offset + 1) % USER_PIPE_BUFFER_CAPACITY;
            }
            pipe->size -= piece;
            pipe->read_total += piece;
            scheduler_wake_event(pipe);
            user_poll_wake();
            return (int64_t)piece;
        }
        if (pipe->writers == 0) {
            return 0;
        }
        if (nonblocking) {
            return -11;
        }
        if (!user_unix_block(pipe)) {
            return -4;
        }
    }
}

/* Descriptor 0, 1 or 2 still on the console becomes an open /dev/tty
   (as dup makes it), so it can be passed with SCM_RIGHTS. false when
   descriptor is not such a one or no open file is free. */
static bool user_console_to_file(struct user_process *process,
                                 int32_t descriptor) {
    if (descriptor < 0 || descriptor >= USER_FIRST_FILE_DESCRIPTOR
        || process->descriptors[descriptor].used
        || process->descriptors[descriptor].closed) {
        return false;
    }
    for (size_t i = 0; i < USER_OPEN_FILE_CAPACITY; i++) {
        if (!open_files[i].used) {
            open_files[i] = (struct user_file_descriptor) {
                .used = true,
                .references = 1,
                .kind = USER_OPEN_FILE_DEVICE,
                .readable = true,
                .writable = true,
                .device = USER_DEVICE_TTY,
                .console_error = descriptor == 2,
            };
            process->descriptors[descriptor] = (struct user_descriptor) {
                .used = true,
                .file_slot = (uint16_t)i,
            };
            return true;
        }
    }
    return false;
}

/* sendmsg and recvmsg: the data, plus SCM_RIGHTS in the control data. */
static int64_t user_unix_message(struct user_process *process,
                                 struct linux_syscall_frame *frame,
                                 struct user_file_descriptor *file,
                                 bool send, uintptr_t message,
                                 const struct linux_iovec *vector,
                                 uint64_t count) {
    bool nonblocking = file->nonblocking
        || (frame->rdx & LINUX_MSG_DONTWAIT) != 0;
    uintptr_t control = *(uint64_t *)(message + 32);
    uint64_t control_length = *(uint64_t *)(message + 40);
    if (control_length != 0
        && (control == 0 || control_length > 4096
            || !paging_user_range_valid(control, control_length, !send,
                                        false))) {
        return -14;
    }
    if (send) {
        struct user_pipe_rights rights = {0};
        uint64_t offset = 0;
        while (offset + 16 <= control_length) {
            uint64_t length = *(uint64_t *)(control + offset);
            int32_t level = *(int32_t *)(control + offset + 8);
            int32_t type = *(int32_t *)(control + offset + 12);
            if (length < 16 || length > control_length - offset) {
                user_unix_release_rights(&rights);
                return -22;
            }
            for (uint64_t i = 0; level == LINUX_SOL_SOCKET
                                 && type == LINUX_SCM_RIGHTS
                                 && i < (length - 16) / 4; i++) {
                int32_t passed = *(int32_t *)(control + offset + 16 + i * 4);
                (void)user_console_to_file(process, passed);
                struct user_file_descriptor *passed_file =
                    passed >= 0 ? user_file_descriptor(process,
                                                       (uint64_t)passed)
                                : NULL;
                if (passed_file == NULL
                    || rights.count == USER_PIPE_RIGHTS_FILES) {
                    user_unix_release_rights(&rights);
                    return passed_file == NULL ? -9 : -109;
                }
                passed_file->references++;
                rights.slots[rights.count++] =
                    process->descriptors[passed].file_slot;
            }
            offset += (length + 7) & ~7ull;
        }
        struct user_pipe *pipe = NULL;
        if (rights.count != 0) {
            if (file->socket_state != USER_SOCKET_CONNECTED) {
                user_unix_release_rights(&rights);
                return -107;
            }
            pipe = &pipes[file->pipe_send_slot];
            if (pipe->rights_count == USER_PIPE_RIGHTS) {
                user_unix_release_rights(&rights);
                return nonblocking ? -11 : -105;
            }
            rights.position = pipe->write_total;
            for (uint64_t i = 0; i < count; i++) {
                rights.length += vector[i].length;
            }
            pipe->rights[pipe->rights_count++] = rights;
        }
        int64_t total = 0;
        int64_t sent = 0;
        for (uint64_t i = 0; i < count; i++) {
            if (vector[i].length == 0) {
                continue;
            }
            sent = user_unix_send(process, frame->rdi, vector[i].base,
                                  vector[i].length, nonblocking, false);
            if (sent < 0) {
                break;
            }
            total += sent;
            if ((uint64_t)sent < vector[i].length) {
                break;
            }
        }
        if (pipe != NULL && total == 0 && pipe->used) {
            /* Nothing went: take the files back out. */
            for (uint8_t i = pipe->rights_count; i > 0; i--) {
                if (pipe->rights[i - 1].position == rights.position
                    && pipe->rights[i - 1].slots[0] == rights.slots[0]) {
                    user_unix_release_rights(&pipe->rights[i - 1]);
                    pipe->rights_count--;
                    for (uint8_t j = i - 1; j < pipe->rights_count; j++) {
                        pipe->rights[j] = pipe->rights[j + 1];
                    }
                    break;
                }
            }
        }
        return total != 0 || sent >= 0 ? total : sent;
    }
    /* A stream read fills the first non-empty piece. */
    uint64_t i = 0;
    while (i < count && vector[i].length == 0) {
        i++;
    }
    struct user_pipe_rights rights = {0};
    int64_t result = user_unix_receive(
        process, frame->rdi, i < count ? vector[i].base : 0,
        i < count ? vector[i].length : 0, nonblocking, false, &rights);
    if (result < 0) {
        return result;
    }
    uint32_t message_flags = 0;
    uint64_t control_used = 0;
    if (rights.count != 0) {
        uint64_t fit = control_length < 16 ? 0 : (control_length - 16) / 4;
        uint8_t given = 0;
        for (uint8_t r = 0; r < rights.count; r++) {
            int64_t installed = r < fit
                ? user_install_slot(process, rights.slots[r],
                                    (frame->rdx & LINUX_MSG_CMSG_CLOEXEC)
                                        != 0)
                : -24;
            if (installed < 0) {
                user_release_file_slot(rights.slots[r]);
                message_flags |= LINUX_MSG_CTRUNC;
                continue;
            }
            *(int32_t *)(control + 16 + given * 4) = (int32_t)installed;
            given++;
        }
        if (given != 0) {
            *(uint64_t *)control = 16 + (uint64_t)given * 4;
            *(int32_t *)(control + 8) = LINUX_SOL_SOCKET;
            *(int32_t *)(control + 12) = LINUX_SCM_RIGHTS;
            control_used = (16 + (uint64_t)given * 4 + 7) & ~7ull;
            if (control_used > control_length) {
                control_used = control_length;
            }
        }
    }
    if (*(uint64_t *)message != 0) {
        *(uint32_t *)(message + 8) = 0; /* the peer has no name */
    }
    *(uint64_t *)(message + 40) = control_used;
    *(uint32_t *)(message + 48) = message_flags;
    return result;
}

static uint32_t user_unix_events(const struct user_file_descriptor *file) {
    if (file->unix_listener != 0) {
        return unix_listeners[file->unix_listener - 1].pending_count != 0
            ? LINUX_POLLIN : 0;
    }
    if (file->socket_state != USER_SOCKET_CONNECTED) {
        return LINUX_POLLOUT | LINUX_POLLHUP;
    }
    const struct user_pipe *receive = &pipes[file->pipe_slot];
    const struct user_pipe *send = &pipes[file->pipe_send_slot];
    bool read_done = file->socket_read_shut || receive->writers == 0;
    bool write_done = file->socket_write_shut || send->readers == 0;
    uint32_t events = 0;
    if (receive->size != 0 || read_done) {
        events |= LINUX_POLLIN;
    }
    if (read_done) {
        events |= LINUX_POLLRDHUP;
    }
    if (read_done && write_done) {
        events |= LINUX_POLLHUP;
    }
    if (write_done || send->size < USER_PIPE_BUFFER_CAPACITY) {
        events |= LINUX_POLLOUT;
    }
    return events;
}

static int64_t user_linux_socket(struct user_process *process,
                                 uint64_t domain, uint64_t type,
                                 uint64_t protocol) {
    if (domain == LINUX_AF_UNIX) {
        return user_unix_socket(process, type, protocol);
    }
    if (domain != LINUX_AF_INET) {
        return -97; /* EAFNOSUPPORT */
    }
    uint64_t kind = type & 0xff;
    if ((kind != LINUX_SOCK_STREAM && kind != LINUX_SOCK_DGRAM)
        || (type & ~(0xffull | LINUX_SOCK_NONBLOCK | LINUX_SOCK_CLOEXEC))
               != 0) {
        return -94; /* ESOCKTNOSUPPORT */
    }
    if (protocol != 0
        && protocol != (kind == LINUX_SOCK_STREAM ? 6u : 17u)) {
        return -93; /* EPROTONOSUPPORT */
    }
    /* Every network path (DNS included) starts here. */
    if (!user_capability_allowed(process, PERMISSION_CAP_NET)) {
        return -13;
    }
    struct user_file_descriptor file = {
        .kind = USER_OPEN_FILE_SOCKET,
        .readable = true,
        .writable = true,
        .nonblocking = (type & LINUX_SOCK_NONBLOCK) != 0,
        .socket_type = (uint8_t)kind,
        .socket_state = USER_SOCKET_NEW,
        .socket_handle = -1,
    };
    return user_install_file(process, &file,
                             (type & LINUX_SOCK_CLOEXEC) != 0);
}

static int64_t user_linux_bind(struct user_process *process,
                               uint64_t descriptor, uintptr_t address,
                               uint64_t length) {
    int64_t error = 0;
    struct user_file_descriptor *file = user_socket_file(process, descriptor,
                                                         &error);
    if (file == NULL) {
        return error;
    }
    if (file->socket_family == LINUX_AF_UNIX) {
        return user_unix_bind(process, descriptor, file, address, length);
    }
    uint8_t ip[4] = {0, 0, 0, 0};
    uint16_t port = 0;
    uint16_t family = 0;
    error = user_read_sockaddr(address, length, ip, &port, &family);
    if (error != 0) {
        return error;
    }
    if (family != LINUX_AF_INET) {
        return -97;
    }
    if (file->socket_type == LINUX_SOCK_DGRAM) {
        if (file->socket_handle >= 0) {
            return -22;
        }
        int id = net_udp_open(port);
        if (id < 0) {
            return id;
        }
        file->socket_handle = id;
        return 0;
    }
    if (file->socket_state != USER_SOCKET_NEW || file->socket_port != 0) {
        return -22;
    }
    if (port == 0) {
        port = net_tcp_pick_port();
    } else if (!net_tcp_port_free(port)) {
        return -98; /* EADDRINUSE */
    }
    file->socket_port = port;
    return 0;
}

static int64_t user_linux_listen(struct user_process *process,
                                 uint64_t descriptor, uint64_t backlog) {
    int64_t error = 0;
    struct user_file_descriptor *file = user_socket_file(process, descriptor,
                                                         &error);
    if (file == NULL) {
        return error;
    }
    if (file->socket_type != LINUX_SOCK_STREAM) {
        return -95; /* EOPNOTSUPP */
    }
    if (file->socket_family == LINUX_AF_UNIX) {
        return user_unix_listen(file);
    }
    if (file->socket_state == USER_SOCKET_LISTENING) {
        return 0;
    }
    if (file->socket_state != USER_SOCKET_NEW) {
        return -22;
    }
    if (file->socket_port == 0) {
        file->socket_port = net_tcp_pick_port();
    }
    int listener = net_tcp_listen(file->socket_port,
                                  (int)(backlog > 64 ? 64 : backlog));
    if (listener < 0) {
        return listener;
    }
    file->socket_handle = listener;
    file->socket_state = USER_SOCKET_LISTENING;
    return 0;
}

static int64_t user_linux_accept(struct user_process *process,
                                 uint64_t descriptor, uintptr_t address,
                                 uintptr_t length_address, uint64_t flags) {
    int64_t error = 0;
    struct user_file_descriptor *file = user_socket_file(process, descriptor,
                                                         &error);
    if (file == NULL) {
        return error;
    }
    if (file->socket_state != USER_SOCKET_LISTENING
        || (flags & ~(uint64_t)(LINUX_SOCK_NONBLOCK | LINUX_SOCK_CLOEXEC))
               != 0) {
        return -22;
    }
    if (file->socket_family == LINUX_AF_UNIX) {
        return user_unix_accept(process, descriptor, address,
                                length_address, flags);
    }
    int handle;
    for (;;) {
        handle = net_tcp_accept(file->socket_handle);
        if (handle != -11) {
            break;
        }
        if (file->nonblocking) {
            return -11;
        }
        if (!user_socket_wait()) {
            return -4;
        }
        /* The descriptor may have been closed by another thread. */
        file = user_socket_file(process, descriptor, &error);
        if (file == NULL || file->socket_state != USER_SOCKET_LISTENING) {
            return file == NULL ? error : -22;
        }
    }
    if (handle < 0) {
        return handle;
    }
    struct user_file_descriptor accepted = {
        .kind = USER_OPEN_FILE_SOCKET,
        .readable = true,
        .writable = true,
        .nonblocking = (flags & LINUX_SOCK_NONBLOCK) != 0,
        .socket_type = LINUX_SOCK_STREAM,
        .socket_state = USER_SOCKET_CONNECTED,
        .socket_handle = handle,
    };
    int64_t new_descriptor = user_install_file(
        process, &accepted, (flags & LINUX_SOCK_CLOEXEC) != 0);
    if (new_descriptor < 0) {
        net_tcp_close(handle);
        return new_descriptor;
    }
    uint8_t local_ip[4];
    uint8_t remote_ip[4];
    uint16_t local_port;
    uint16_t remote_port;
    net_tcp_endpoints(handle, local_ip, &local_port, remote_ip, &remote_port);
    (void)user_write_sockaddr(address, length_address, remote_ip,
                              remote_port);
    return new_descriptor;
}

static int64_t user_linux_connect(struct user_process *process,
                                  uint64_t descriptor, uintptr_t address,
                                  uint64_t length) {
    int64_t error = 0;
    struct user_file_descriptor *file = user_socket_file(process, descriptor,
                                                         &error);
    if (file == NULL) {
        return error;
    }
    if (file->socket_family == LINUX_AF_UNIX) {
        return user_unix_connect(process, file, address, length);
    }
    uint8_t ip[4] = {0, 0, 0, 0};
    uint16_t port = 0;
    uint16_t family = 0;
    error = user_read_sockaddr(address, length, ip, &port, &family);
    if (error != 0) {
        return error;
    }
    if (file->socket_type == LINUX_SOCK_DGRAM) {
        if (family == LINUX_AF_UNSPEC) {
            file->socket_state = USER_SOCKET_NEW;
            return 0;
        }
        error = user_udp_ready(file);
        if (error != 0) {
            return error;
        }
        for (int i = 0; i < 4; i++) {
            file->socket_peer_ip[i] = ip[i];
        }
        file->socket_peer_port = port;
        file->socket_state = USER_SOCKET_CONNECTED;
        return 0;
    }
    if (family != LINUX_AF_INET) {
        return -97;
    }
    if (file->socket_state == USER_SOCKET_CONNECTED) {
        return -106; /* EISCONN */
    }
    if (file->socket_state == USER_SOCKET_LISTENING) {
        return -22;
    }
    if (file->socket_state == USER_SOCKET_NEW) {
        if (ip[0] == 127) {
            return -111; /* nothing listens on loopback */
        }
        if (port == 0) {
            return -22;
        }
        int handle = net_tcp_connect_from(ip, port, file->socket_port);
        if (handle < 0) {
            uint8_t local[4];
            net_local_address(local);
            return local[0] == 0 && local[1] == 0 ? -101 : -105;
        }
        file->socket_handle = handle;
        file->socket_state = USER_SOCKET_CONNECTING;
        file->socket_error = 0;
        if (file->nonblocking) {
            return -115; /* EINPROGRESS */
        }
    } else if (file->nonblocking) {
        error = user_tcp_settle(file);
        return error == -115 ? -114 : error; /* EALREADY */
    }
    for (;;) {
        error = user_tcp_settle(file);
        if (error != -115) {
            if (error != 0) {
                file->socket_error = 0; /* reported here instead */
            }
            return error;
        }
        if (!user_socket_wait()) {
            return -4;
        }
        file = user_socket_file(process, descriptor, &error);
        if (file == NULL) {
            return error;
        }
    }
}

/* Sends from user memory (or kernel memory when kernel_buffer). */
static int64_t user_socket_send(struct user_process *process,
                                uint64_t descriptor, uintptr_t buffer,
                                size_t length, uint64_t flags,
                                const uint8_t *to_ip, uint16_t to_port,
                                bool kernel_buffer) {
    int64_t error = 0;
    struct user_file_descriptor *file = user_socket_file(process, descriptor,
                                                         &error);
    if (file == NULL) {
        return error;
    }
    if (!kernel_buffer && length != 0
        && !paging_user_range_valid(buffer, length, false, false)) {
        return -14;
    }
    bool nonblocking = file->nonblocking || (flags & LINUX_MSG_DONTWAIT);
    if (file->socket_family == LINUX_AF_UNIX) {
        return user_unix_send(process, descriptor, buffer, length,
                              nonblocking, kernel_buffer);
    }
    if (file->socket_type == LINUX_SOCK_DGRAM) {
        uint8_t ip[4];
        uint16_t port;
        if (to_ip != NULL) {
            for (int i = 0; i < 4; i++) {
                ip[i] = to_ip[i];
            }
            port = to_port;
        } else if (file->socket_state == USER_SOCKET_CONNECTED) {
            for (int i = 0; i < 4; i++) {
                ip[i] = file->socket_peer_ip[i];
            }
            port = file->socket_peer_port;
        } else {
            return -89; /* EDESTADDRREQ */
        }
        error = user_udp_ready(file);
        if (error != 0) {
            return error;
        }
        return net_udp_send(file->socket_handle, ip, port,
                            (const void *)buffer, length);
    }
    if (file->socket_state == USER_SOCKET_CONNECTING) {
        while ((error = user_tcp_settle(file)) == -115) {
            if (nonblocking) {
                return -11;
            }
            if (!user_socket_wait()) {
                return -4;
            }
            file = user_socket_file(process, descriptor, &error);
            if (file == NULL) {
                return error;
            }
        }
        if (error != 0) {
            return error;
        }
    }
    if (file->socket_state != USER_SOCKET_CONNECTED) {
        return -107; /* ENOTCONN */
    }
    size_t sent = 0;
    while (sent < length || length == 0) {
        if (file->socket_write_shut || !net_tcp_can_send(file->socket_handle)) {
            int tcp_error = net_tcp_error(file->socket_handle);
            error = tcp_error != 0 ? tcp_error : -32; /* EPIPE */
            return sent != 0 ? (int64_t)sent : error;
        }
        if (length == 0) {
            return 0;
        }
        size_t queued = net_tcp_send(file->socket_handle,
                                     (const uint8_t *)buffer + sent,
                                     length - sent);
        sent += queued;
        if (sent == length) {
            break;
        }
        if (queued == 0) {
            if (nonblocking) {
                return sent != 0 ? (int64_t)sent : -11;
            }
            if (!user_socket_wait()) {
                return sent != 0 ? (int64_t)sent : -4;
            }
            file = user_socket_file(process, descriptor, &error);
            if (file == NULL) {
                return sent != 0 ? (int64_t)sent : error;
            }
            if (!kernel_buffer
                && !paging_user_range_valid(buffer + sent, length - sent,
                                            false, false)) {
                return sent != 0 ? (int64_t)sent : -14;
            }
        }
    }
    return (int64_t)sent;
}

/* Receives into user memory (or kernel memory when kernel_buffer). */
static int64_t user_socket_receive(struct user_process *process,
                                   uint64_t descriptor, uintptr_t buffer,
                                   size_t length, uint64_t flags,
                                   uint8_t from_ip[4], uint16_t *from_port,
                                   bool kernel_buffer) {
    int64_t error = 0;
    struct user_file_descriptor *file = user_socket_file(process, descriptor,
                                                         &error);
    if (file == NULL) {
        return error;
    }
    if ((flags & LINUX_MSG_PEEK) != 0) {
        return -95;
    }
    bool nonblocking = file->nonblocking || (flags & LINUX_MSG_DONTWAIT);
    if (file->socket_family == LINUX_AF_UNIX) {
        return user_unix_receive(process, descriptor, buffer, length,
                                 nonblocking, kernel_buffer, NULL);
    }
    for (;;) {
        if (!kernel_buffer && length != 0
            && !paging_user_range_valid(buffer, length, true, false)) {
            return -14;
        }
        if (file->socket_type == LINUX_SOCK_DGRAM) {
            error = user_udp_ready(file);
            if (error != 0) {
                return error;
            }
            uint8_t ip[4];
            uint16_t port;
            long got = net_udp_receive(file->socket_handle, (void *)buffer,
                                       length, ip, &port);
            if (got != -11) {
                if (got >= 0 && from_ip != NULL) {
                    for (int i = 0; i < 4; i++) {
                        from_ip[i] = ip[i];
                    }
                    *from_port = port;
                }
                return got;
            }
        } else {
            if (file->socket_state == USER_SOCKET_CONNECTING) {
                error = user_tcp_settle(file);
                if (error != 0 && error != -115) {
                    return error;
                }
            }
            if (file->socket_state == USER_SOCKET_CONNECTED) {
                size_t got = net_tcp_receive(file->socket_handle,
                                             (void *)buffer, length);
                if (got != 0 || length == 0) {
                    if (from_ip != NULL) {
                        uint8_t local[4];
                        uint16_t local_port;
                        net_tcp_endpoints(file->socket_handle, local,
                                          &local_port, from_ip, from_port);
                    }
                    return (int64_t)got;
                }
                enum net_tcp_status status =
                    net_tcp_status(file->socket_handle);
                if (status == NET_TCP_FINISHED || file->socket_read_shut) {
                    return 0;
                }
                if (status == NET_TCP_FAILED) {
                    int tcp_error = net_tcp_error(file->socket_handle);
                    return tcp_error != 0 ? tcp_error : 0;
                }
            } else if (file->socket_state != USER_SOCKET_CONNECTING) {
                return -107;
            }
        }
        if (nonblocking) {
            return -11;
        }
        if (!user_socket_wait()) {
            return -4;
        }
        file = user_socket_file(process, descriptor, &error);
        if (file == NULL) {
            return error;
        }
    }
}

static int64_t user_linux_sendto(struct user_process *process,
                                 struct linux_syscall_frame *frame) {
    uint8_t ip[4];
    uint16_t port = 0;
    uint16_t family = 0;
    const uint8_t *to = NULL;
    if (frame->r8 != 0) {
        int64_t error = user_read_sockaddr((uintptr_t)frame->r8, frame->r9,
                                           ip, &port, &family);
        if (error != 0) {
            return error;
        }
        if (family != LINUX_AF_INET) {
            return -97;
        }
        to = ip;
    }
    size_t length = frame->rdx > USER_SOCKET_IO_MAX ? USER_SOCKET_IO_MAX
                                                    : (size_t)frame->rdx;
    return user_socket_send(process, frame->rdi, (uintptr_t)frame->rsi,
                            length, frame->r10, to, port, false);
}

static int64_t user_linux_recvfrom(struct user_process *process,
                                   struct linux_syscall_frame *frame) {
    uint8_t ip[4] = {0, 0, 0, 0};
    uint16_t port = 0;
    size_t length = frame->rdx > USER_SOCKET_IO_MAX ? USER_SOCKET_IO_MAX
                                                    : (size_t)frame->rdx;
    int64_t result = user_socket_receive(
        process, frame->rdi, (uintptr_t)frame->rsi, length, frame->r10, ip,
        &port, false);
    if (result >= 0 && frame->r8 != 0) {
        int64_t error = user_write_sockaddr((uintptr_t)frame->r8,
                                            (uintptr_t)frame->r9, ip, port);
        if (error != 0) {
            return error;
        }
    }
    return result;
}

/* struct msghdr: name 0, namelen 8, iov 16, iovlen 24, control 32,
   controllen 40, flags 48. */
static int64_t user_linux_message(struct user_process *process,
                                  struct linux_syscall_frame *frame,
                                  bool send) {
    uintptr_t message = (uintptr_t)frame->rsi;
    if (!paging_user_range_valid(message, 56, !send, false)) {
        return -14;
    }
    uintptr_t name = *(uint64_t *)message;
    uint32_t name_length = *(uint32_t *)(message + 8);
    uintptr_t iovecs = *(uint64_t *)(message + 16);
    uint64_t count = *(uint64_t *)(message + 24);
    if (count > USER_IOV_MAX
        || (count != 0
            && !paging_user_range_valid(
                iovecs, count * sizeof(struct linux_iovec), false, false))) {
        return count > USER_IOV_MAX ? -22 : -14;
    }
    const struct linux_iovec *vector = (const struct linux_iovec *)iovecs;
    int64_t error = 0;
    struct user_file_descriptor *file = user_socket_file(process, frame->rdi,
                                                         &error);
    if (file == NULL) {
        return error;
    }
    if (file->socket_family == LINUX_AF_UNIX) {
        return user_unix_message(process, frame, file, send, message,
                                 vector, count);
    }
    bool datagram = file->socket_type == LINUX_SOCK_DGRAM;
    uint8_t ip[4] = {0, 0, 0, 0};
    uint16_t port = 0;
    if (send) {
        const uint8_t *to = NULL;
        if (name != 0) {
            uint16_t family = 0;
            error = user_read_sockaddr(name, name_length, ip, &port, &family);
            if (error != 0) {
                return error;
            }
            to = ip;
        }
        if (datagram) {
            /* One datagram: gather the pieces first. */
            uint8_t gathered[USER_UDP_MAX];
            size_t total = 0;
            for (uint64_t i = 0; i < count; i++) {
                if (vector[i].length > sizeof(gathered) - total) {
                    return -90; /* EMSGSIZE */
                }
                if (vector[i].length != 0
                    && !paging_user_range_valid(vector[i].base,
                                                vector[i].length, false,
                                                false)) {
                    return -14;
                }
                for (uint64_t j = 0; j < vector[i].length; j++) {
                    gathered[total++] = ((const uint8_t *)vector[i].base)[j];
                }
            }
            return user_socket_send(process, frame->rdi,
                                    (uintptr_t)gathered, total, frame->rdx,
                                    to, port, true);
        }
        int64_t total = 0;
        for (uint64_t i = 0; i < count; i++) {
            if (vector[i].length == 0) {
                continue;
            }
            int64_t sent = user_socket_send(process, frame->rdi,
                                            vector[i].base, vector[i].length,
                                            frame->rdx, NULL, 0, false);
            if (sent < 0) {
                return total != 0 ? total : sent;
            }
            total += sent;
            if ((uint64_t)sent < vector[i].length) {
                break;
            }
        }
        return total;
    }
    int64_t result;
    if (datagram) {
        uint8_t received[USER_UDP_MAX];
        result = user_socket_receive(process, frame->rdi,
                                     (uintptr_t)received, sizeof(received),
                                     frame->rdx, ip, &port, true);
        if (result >= 0) {
            size_t offset = 0;
            for (uint64_t i = 0; i < count && offset < (size_t)result; i++) {
                size_t piece = vector[i].length;
                if (piece > (size_t)result - offset) {
                    piece = (size_t)result - offset;
                }
                if (piece != 0
                    && !paging_user_range_valid(vector[i].base, piece, true,
                                                false)) {
                    return -14;
                }
                for (size_t j = 0; j < piece; j++) {
                    ((uint8_t *)vector[i].base)[j] = received[offset + j];
                }
                offset += piece;
            }
            result = (int64_t)offset;
        }
    } else {
        /* A stream read fills the first non-empty piece (short reads are
           allowed). */
        uint64_t i = 0;
        while (i < count && vector[i].length == 0) {
            i++;
        }
        result = user_socket_receive(
            process, frame->rdi, i < count ? vector[i].base : 0,
            i < count ? vector[i].length : 0, frame->rdx, ip, &port, false);
    }
    if (result >= 0) {
        if (name != 0) {
            error = user_write_sockaddr(name, message + 8, ip, port);
            if (error != 0) {
                return error;
            }
        }
        *(uint64_t *)(message + 40) = 0;          /* no control data */
        *(uint32_t *)(message + 48) = 0;          /* flags */
    }
    return result;
}

static int64_t user_linux_shutdown(struct user_process *process,
                                   uint64_t descriptor, uint64_t how) {
    int64_t error = 0;
    struct user_file_descriptor *file = user_socket_file(process, descriptor,
                                                         &error);
    if (file == NULL) {
        return error;
    }
    if (how > 2) {
        return -22;
    }
    if (file->socket_state != USER_SOCKET_CONNECTED) {
        return -107;
    }
    if (file->socket_family == LINUX_AF_UNIX) {
        file->socket_read_shut |= how != 1;
        if (how != 0 && !file->socket_write_shut) {
            file->socket_write_shut = true;
            user_unix_pipe_put(file->pipe_send_slot, false);
        }
        return 0;
    }
    if (how != 1) {
        file->socket_read_shut = true;
    }
    if (how != 0 && file->socket_type == LINUX_SOCK_STREAM) {
        file->socket_write_shut = true;
        net_tcp_shutdown(file->socket_handle);
    }
    return 0;
}

static int64_t user_linux_socket_name(struct user_process *process,
                                      uint64_t descriptor, uintptr_t address,
                                      uintptr_t length_address, bool peer) {
    int64_t error = 0;
    struct user_file_descriptor *file = user_socket_file(process, descriptor,
                                                         &error);
    if (file == NULL) {
        return error;
    }
    if (file->socket_family == LINUX_AF_UNIX) {
        if (peer && file->socket_state != USER_SOCKET_CONNECTED) {
            return -107;
        }
        return user_unix_write_name(address, length_address);
    }
    uint8_t ip[4] = {0, 0, 0, 0};
    uint16_t port = 0;
    if (file->socket_type == LINUX_SOCK_DGRAM) {
        if (peer) {
            if (file->socket_state != USER_SOCKET_CONNECTED) {
                return -107;
            }
            for (int i = 0; i < 4; i++) {
                ip[i] = file->socket_peer_ip[i];
            }
            port = file->socket_peer_port;
        } else {
            net_local_address(ip);
            port = file->socket_handle >= 0
                       ? net_udp_port(file->socket_handle) : 0;
        }
    } else if (file->socket_state == USER_SOCKET_CONNECTED
               || file->socket_state == USER_SOCKET_CONNECTING) {
        uint8_t local_ip[4];
        uint8_t remote_ip[4];
        uint16_t local_port;
        uint16_t remote_port;
        net_tcp_endpoints(file->socket_handle, local_ip, &local_port,
                          remote_ip, &remote_port);
        for (int i = 0; i < 4; i++) {
            ip[i] = peer ? remote_ip[i] : local_ip[i];
        }
        port = peer ? remote_port : local_port;
    } else if (peer) {
        return -107;
    } else {
        port = file->socket_port;
    }
    return user_write_sockaddr(address, length_address, ip, port);
}

static int64_t user_linux_getsockopt(struct user_process *process,
                                     struct linux_syscall_frame *frame) {
    int64_t error = 0;
    struct user_file_descriptor *file = user_socket_file(process, frame->rdi,
                                                         &error);
    if (file == NULL) {
        return error;
    }
    uintptr_t value = (uintptr_t)frame->r10;
    uintptr_t length = (uintptr_t)frame->r8;
    if (!paging_user_range_valid(length, 4, true, false)
        || *(uint32_t *)length < 4
        || !paging_user_range_valid(value, 4, true, false)) {
        return -14;
    }
    int32_t result = 0;
    if (frame->rsi == LINUX_SOL_SOCKET && frame->rdx == LINUX_SO_ERROR) {
        if (file->socket_type == LINUX_SOCK_STREAM) {
            (void)user_tcp_settle(file);
        }
        result = -file->socket_error;
        file->socket_error = 0;
    } else if (frame->rsi == LINUX_SOL_SOCKET
               && frame->rdx == LINUX_SO_TYPE) {
        result = file->socket_type;
    }
    *(int32_t *)value = result;
    *(uint32_t *)length = 4;
    return 0;
}

/* Ready events of one descriptor, for poll and select. */
static uint32_t user_descriptor_events(struct user_process *process,
                                       uint64_t descriptor) {
    if (descriptor < USER_FIRST_FILE_DESCRIPTOR
        && descriptor < USER_DESCRIPTOR_CAPACITY
        && !process->descriptors[descriptor].used) {
        if (process->descriptors[descriptor].closed) {
            return LINUX_POLLNVAL;
        }
        /* The console: output always fits; input readiness is unknown,
           so stdin only reports when polled with a timeout of 0 too. */
        if (descriptor != 0) {
            return LINUX_POLLOUT;
        }
        return console_pending != NULL && console_pending() != 0
            ? LINUX_POLLIN : 0;
    }
    struct user_file_descriptor *file = user_file_descriptor(process,
                                                             descriptor);
    if (file == NULL) {
        return LINUX_POLLNVAL;
    }
    if (file->kind == USER_OPEN_FILE_PIPE_READ
        || file->kind == USER_OPEN_FILE_PIPE_WRITE) {
        struct user_pipe *pipe = user_file_pipe(file);
        if (pipe == NULL) {
            return LINUX_POLLNVAL;
        }
        if (file->kind == USER_OPEN_FILE_PIPE_READ) {
            return (pipe->size != 0 ? LINUX_POLLIN : 0)
                 | (pipe->writers == 0 ? LINUX_POLLHUP : 0);
        }
        return pipe->readers == 0 ? LINUX_POLLERR
             : pipe->size < USER_PIPE_BUFFER_CAPACITY ? LINUX_POLLOUT : 0;
    }
    if (file->kind == USER_OPEN_FILE_DEVICE
        && file->device == USER_DEVICE_TTY) {
        return (file->writable ? LINUX_POLLOUT : 0)
             | (file->readable && console_pending != NULL
                && console_pending() != 0 ? LINUX_POLLIN : 0);
    }
    if (file->kind != USER_OPEN_FILE_SOCKET) {
        return LINUX_POLLIN | LINUX_POLLOUT;
    }
    if (file->socket_family == LINUX_AF_UNIX) {
        return user_unix_events(file);
    }
    if (file->socket_type == LINUX_SOCK_DGRAM) {
        return LINUX_POLLOUT
             | (file->socket_handle >= 0
                    && net_udp_readable(file->socket_handle)
                ? LINUX_POLLIN : 0);
    }
    switch (file->socket_state) {
    case USER_SOCKET_LISTENING:
        return net_tcp_accept_ready(file->socket_handle) ? LINUX_POLLIN : 0;
    case USER_SOCKET_CONNECTING: {
        int64_t error = user_tcp_settle(file);
        if (error == -115) {
            return 0;
        }
        if (error != 0) {
            return LINUX_POLLOUT | LINUX_POLLERR | LINUX_POLLHUP;
        }
        break;
    }
    case USER_SOCKET_CONNECTED:
        break;
    default:
        return LINUX_POLLOUT | LINUX_POLLHUP;
    }
    uint32_t events = 0;
    if (net_tcp_readable(file->socket_handle) || file->socket_read_shut) {
        events |= LINUX_POLLIN;
    }
    if (net_tcp_status(file->socket_handle) == NET_TCP_FAILED) {
        events |= LINUX_POLLERR | LINUX_POLLHUP;
    } else if (net_tcp_can_send(file->socket_handle)
               && net_tcp_send_space(file->socket_handle) != 0) {
        events |= LINUX_POLLOUT;
    }
    return events;
}

/* Milliseconds to an absolute tick; UINT64_MAX means forever. */
static uint64_t user_poll_deadline(int64_t milliseconds) {
    if (milliseconds < 0) {
        return UINT64_MAX;
    }
    return timer_ticks() + ((uint64_t)milliseconds + 9) / 10;
}

static int64_t user_poll(struct user_process *process, uintptr_t address,
                         uint64_t count, uint64_t deadline) {
    if (count > USER_POLL_MAX) {
        return -22;
    }
    if (count != 0
        && !paging_user_range_valid(address, count * 8, true, false)) {
        return -14;
    }
    for (;;) {
        net_poll();
        if (count != 0
            && !paging_user_range_valid(address, count * 8, true, false)) {
            return -14;
        }
        int64_t ready = 0;
        for (uint64_t i = 0; i < count; i++) {
            uint8_t *entry = (uint8_t *)address + i * 8;
            int32_t descriptor = *(int32_t *)entry;
            uint16_t wanted = *(uint16_t *)(entry + 4);
            uint16_t events = 0;
            if (descriptor >= 0) {
                events = (uint16_t)user_descriptor_events(process,
                                                          (uint64_t)descriptor);
                events &= wanted | LINUX_POLLERR | LINUX_POLLHUP
                        | LINUX_POLLNVAL;
            }
            *(uint16_t *)(entry + 6) = events;
            ready += events != 0 ? 1 : 0;
        }
        if (ready != 0 || timer_ticks() >= deadline) {
            return ready;
        }
        if (!user_socket_wait()) {
            return -4;
        }
    }
}

/* select/pselect6: fd_set bitmaps of 64-bit words. */
static int64_t user_select(struct user_process *process, uint64_t count,
                           uintptr_t read_set, uintptr_t write_set,
                           uintptr_t except_set, uint64_t deadline) {
    if (count > 1024) {
        return -22;
    }
    size_t bytes = (size_t)((count + 63) / 64) * 8;
    uint64_t wanted_read[16] = {0};
    uint64_t wanted_write[16] = {0};
    uintptr_t sets[3] = {read_set, write_set, except_set};
    for (int s = 0; s < 3; s++) {
        if (sets[s] != 0 && bytes != 0
            && !paging_user_range_valid(sets[s], bytes, true, false)) {
            return -14;
        }
    }
    for (size_t w = 0; w < bytes / 8; w++) {
        wanted_read[w] = read_set != 0 ? ((uint64_t *)read_set)[w] : 0;
        wanted_write[w] = write_set != 0 ? ((uint64_t *)write_set)[w] : 0;
    }
    for (;;) {
        net_poll();
        int64_t ready = 0;
        uint64_t out_read[16] = {0};
        uint64_t out_write[16] = {0};
        for (uint64_t fd = 0; fd < count; fd++) {
            uint64_t bit = 1ull << (fd % 64);
            bool want_read = (wanted_read[fd / 64] & bit) != 0;
            bool want_write = (wanted_write[fd / 64] & bit) != 0;
            if (!want_read && !want_write) {
                continue;
            }
            uint32_t events = user_descriptor_events(process, fd);
            if ((events & LINUX_POLLNVAL) != 0) {
                return -9;
            }
            if (want_read
                && (events & (LINUX_POLLIN | LINUX_POLLHUP | LINUX_POLLERR))) {
                out_read[fd / 64] |= bit;
                ready++;
            }
            if (want_write && (events & (LINUX_POLLOUT | LINUX_POLLERR))) {
                out_write[fd / 64] |= bit;
                ready++;
            }
        }
        if (ready != 0 || timer_ticks() >= deadline) {
            for (size_t w = 0; w < bytes / 8; w++) {
                if (read_set != 0) {
                    ((uint64_t *)read_set)[w] = out_read[w];
                }
                if (write_set != 0) {
                    ((uint64_t *)write_set)[w] = out_write[w];
                }
                if (except_set != 0) {
                    ((uint64_t *)except_set)[w] = 0;
                }
            }
            return ready;
        }
        if (!user_socket_wait()) {
            return -4;
        }
    }
}

/* Reads a struct timespec (or timeval when micro) into a deadline. */
static int64_t user_time_deadline(uintptr_t address, bool micro,
                                  uint64_t *deadline) {
    if (address == 0) {
        *deadline = UINT64_MAX;
        return 0;
    }
    if (!paging_user_range_valid(address, 16, false, false)) {
        return -14;
    }
    int64_t seconds = *(int64_t *)address;
    int64_t fraction = *(int64_t *)(address + 8);
    if (seconds < 0 || fraction < 0
        || fraction >= (micro ? 1000000 : 1000000000)) {
        return -22;
    }
    uint64_t milliseconds = (uint64_t)seconds * 1000
                          + (uint64_t)fraction / (micro ? 1000 : 1000000);
    if (seconds > 100000000) {
        *deadline = UINT64_MAX;
        return 0;
    }
    *deadline = user_poll_deadline((int64_t)milliseconds);
    return 0;
}

static int64_t user_linux_fcntl(struct user_process *process,
                                uint64_t descriptor, uint64_t command,
                                uint64_t argument) {
    if (descriptor >= USER_DESCRIPTOR_CAPACITY) {
        return -9;
    }
    struct user_descriptor *entry = &process->descriptors[descriptor];
    struct user_file_descriptor *file = user_file_descriptor(process,
                                                             descriptor);
    bool console = descriptor < USER_FIRST_FILE_DESCRIPTOR && !entry->used
                && !entry->closed;
    if (file == NULL && !console) {
        return -9;
    }
    switch (command) {
    case 0:    /* F_DUPFD */
    case 1030: /* F_DUPFD_CLOEXEC */
        return user_duplicate_descriptor(process, descriptor, argument, false,
                                         command == 1030, false);
    case 1: /* F_GETFD */
        return entry->close_on_exec ? 1 : 0;
    case 2: /* F_SETFD */
        if (file != NULL) {
            entry->close_on_exec = (argument & 1) != 0;
        }
        return 0;
    case 3: { /* F_GETFL */
        if (file == NULL) {
            return descriptor == 0 ? 0 : 1;
        }
        int64_t flags = file->readable && file->writable ? 2
                      : file->writable ? 1 : 0;
        flags |= file->nonblocking ? LINUX_O_NONBLOCK : 0;
        flags |= file->append ? LINUX_O_APPEND : 0;
        return flags;
    }
    case 4: /* F_SETFL */
        if (file != NULL) {
            file->nonblocking = (argument & LINUX_O_NONBLOCK) != 0;
            if (file->kind == USER_OPEN_FILE_VFS) {
                file->append = (argument & LINUX_O_APPEND) != 0;
            }
        }
        return 0;
    case 5: /* F_GETLK: nobody else holds a lock */
        if (file == NULL || file->kind != USER_OPEN_FILE_VFS) {
            return -22;
        }
        if (!paging_user_range_valid((uintptr_t)argument, 2, true, false)) {
            return -14;
        }
        *(uint16_t *)(uintptr_t)argument = 2; /* l_type = F_UNLCK */
        return 0;
    case 6: /* F_SETLK */
    case 7: /* F_SETLKW */
        /* Advisory locks are granted at once; OPOS does not track them
           between processes yet (docs/linux-programs.md). */
        return file != NULL && file->kind == USER_OPEN_FILE_VFS ? 0 : -22;
    default:
        return -22;
    }
}

/* Socket, poll, select and fcntl calls. Returns false when number is not
   one of them. */
static bool user_linux_socket_syscall(struct user_process *process,
                                      struct linux_syscall_frame *frame,
                                      uint64_t number) {
    int64_t result;
    switch (number) {
    case 41:
        result = user_linux_socket(process, frame->rdi, frame->rsi,
                                   frame->rdx);
        break;
    case 42:
        result = user_linux_connect(process, frame->rdi,
                                    (uintptr_t)frame->rsi, frame->rdx);
        break;
    case 43:
        result = user_linux_accept(process, frame->rdi, (uintptr_t)frame->rsi,
                                   (uintptr_t)frame->rdx, 0);
        break;
    case 288:
        result = user_linux_accept(process, frame->rdi, (uintptr_t)frame->rsi,
                                   (uintptr_t)frame->rdx, frame->r10);
        break;
    case 44:
        result = user_linux_sendto(process, frame);
        break;
    case 45:
        result = user_linux_recvfrom(process, frame);
        break;
    case 46:
        result = user_linux_message(process, frame, true);
        break;
    case 47:
        result = user_linux_message(process, frame, false);
        break;
    case 48:
        result = user_linux_shutdown(process, frame->rdi, frame->rsi);
        break;
    case 49:
        result = user_linux_bind(process, frame->rdi, (uintptr_t)frame->rsi,
                                 frame->rdx);
        break;
    case 50:
        result = user_linux_listen(process, frame->rdi, frame->rsi);
        break;
    case 51:
    case 52:
        result = user_linux_socket_name(process, frame->rdi,
                                        (uintptr_t)frame->rsi,
                                        (uintptr_t)frame->rdx, number == 52);
        break;
    case 53:
        result = user_linux_socketpair(process, frame->rdi, frame->rsi,
                                       frame->rdx, (uintptr_t)frame->r10);
        break;
    case 54: { /* setsockopt: accepted and ignored */
        int64_t error = 0;
        result = user_socket_file(process, frame->rdi, &error) != NULL
                     ? 0 : error;
        break;
    }
    case 55:
        result = user_linux_getsockopt(process, frame);
        break;
    case 7:
        result = user_poll(process, (uintptr_t)frame->rdi, frame->rsi,
                           user_poll_deadline((int32_t)frame->rdx));
        break;
    case 271: {
        uint64_t deadline;
        result = user_time_deadline((uintptr_t)frame->rdx, false, &deadline);
        if (result == 0) {
            result = user_poll(process, (uintptr_t)frame->rdi, frame->rsi,
                               deadline);
        }
        break;
    }
    case 23:
    case 270: {
        uint64_t deadline;
        result = user_time_deadline((uintptr_t)frame->r8, number == 23,
                                    &deadline);
        if (result == 0) {
            result = user_select(process, frame->rdi, (uintptr_t)frame->rsi,
                                 (uintptr_t)frame->rdx,
                                 (uintptr_t)frame->r10, deadline);
        }
        break;
    }
    case 72:
        result = user_linux_fcntl(process, frame->rdi, frame->rsi,
                                  frame->rdx);
        break;
    default:
        return false;
    }
    frame->rax = (uint64_t)result;
    return true;
}

/*
 * Wall-clock time: the real-time clock read once (taken as UTC), then
 * advanced with the monotonic timer.
 */
static bool user_wall_clock_known;
static int64_t user_wall_clock_offset; /* seconds: wall minus monotonic */

static int64_t user_days_from_civil(int64_t year, unsigned month,
                                    unsigned day) {
    year -= month <= 2;
    int64_t era = (year >= 0 ? year : year - 399) / 400;
    unsigned year_of_era = (unsigned)(year - era * 400);
    unsigned day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5
                         + day - 1;
    unsigned day_of_era = year_of_era * 365 + year_of_era / 4
                        - year_of_era / 100 + day_of_year;
    return era * 146097 + (int64_t)day_of_era - 719468;
}

static void user_wall_time(uint64_t *seconds, uint64_t *nanoseconds) {
    uint64_t monotonic_seconds;
    timer_monotonic_time(&monotonic_seconds, nanoseconds);
    if (!user_wall_clock_known) {
        struct rtc_time now;
        if (rtc_read(&now) && now.month >= 1 && now.month <= 12) {
            int64_t wall = user_days_from_civil(now.year, now.month, now.day)
                * 86400 + now.hour * 3600 + now.minute * 60 + now.second;
            user_wall_clock_offset = wall - (int64_t)monotonic_seconds;
            user_wall_clock_known = true;
        }
    }
    *seconds = (uint64_t)((int64_t)monotonic_seconds + user_wall_clock_offset);
}

static int64_t user_linux_getrandom(uintptr_t buffer, size_t length) {
    if (length > 4096) {
        length = 4096;
    }
    if (length != 0 && !paging_user_range_valid(buffer, length, true, false)) {
        return -14;
    }
    bool hardware_random = user_rdrand_supported();
    for (size_t i = 0; i < length; i += 8) {
        uint64_t word = user_random_word(hardware_random);
        for (size_t j = 0; j < 8 && i + j < length; j++) {
            ((uint8_t *)buffer)[i + j] = (uint8_t)(word >> (j * 8));
        }
    }
    return (int64_t)length;
}

/* A pid for the sched_* calls: 0 (the caller), or the process or one of
   its threads. Other processes are out of reach (ESRCH). */
static bool user_linux_sched_target(const struct user_process *process,
                                    int64_t pid) {
    if (pid == 0 || (uint64_t)pid == process->id) {
        return true;
    }
    for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY; i++) {
        if (user_threads[i].active && user_threads[i].process == process
            && user_threads[i].id == (uint64_t)pid) {
            return true;
        }
    }
    return false;
}

/* The calls of one Linux system call number in 140-148, 203 and 204;
   see the dispatcher. Returns the result or a negative errno. */
static int64_t user_linux_scheduling(const struct user_process *process,
                                     uint64_t number,
                                     const struct linux_syscall_frame *frame) {
    enum { SCHED_OTHER = 0, SCHED_FIFO = 1, SCHED_RR = 2, SCHED_BATCH = 3,
           SCHED_IDLE = 5, SCHED_RESET_ON_FORK = 0x40000000 };
    /* get_priority_max and get_priority_min take only a policy. */
    if (number == 146 || number == 147) {
        uint64_t policy = frame->rdi;
        if (policy == SCHED_FIFO || policy == SCHED_RR) {
            return number == 146 ? 99 : 1;
        }
        return policy == SCHED_OTHER || policy == SCHED_BATCH
            || policy == SCHED_IDLE ? 0 : -22;
    }

    /* getpriority and setpriority: which (process, group, user), who. */
    if (number == 140 || number == 141) {
        uint64_t which = frame->rdi;
        int64_t who = (int64_t)(int32_t)frame->rsi;
        if (which > 2) {
            return -22;
        }
        if (which == 0 && !user_linux_sched_target(process, who)) {
            return -3;
        }
        if (number == 140) {
            return 20; /* 20 - nice; the libc turns it into nice 0 */
        }
        int32_t nice = (int32_t)frame->rdx;
        return nice < 0 ? -13 : 0; /* a higher nice is accepted, unused */
    }

    int64_t pid = (int64_t)(int32_t)frame->rdi;
    if (pid < 0) {
        return -22;
    }
    if (!user_linux_sched_target(process, pid)) {
        return -3;
    }

    switch (number) {
    case 142:   /* sched_setparam */
    case 144: { /* sched_setscheduler */
        uintptr_t param = number == 142 ? (uintptr_t)frame->rsi
                                        : (uintptr_t)frame->rdx;
        if (!paging_user_range_valid(param, sizeof(int32_t), false, false)) {
            return -22;
        }
        int32_t priority = *(const int32_t *)param;
        if (number == 144) {
            uint64_t policy = frame->rsi & ~(uint64_t)SCHED_RESET_ON_FORK;
            if (policy == SCHED_FIFO || policy == SCHED_RR) {
                return priority >= 1 && priority <= 99 ? -1 : -22;
            }
            if (policy != SCHED_OTHER && policy != SCHED_BATCH
                && policy != SCHED_IDLE) {
                return -22;
            }
        }
        return priority == 0 ? 0 : -22;
    }
    case 143: { /* sched_getparam */
        uintptr_t param = (uintptr_t)frame->rsi;
        if (!paging_user_range_valid(param, sizeof(int32_t), true, false)) {
            return -22;
        }
        *(int32_t *)param = 0;
        return 0;
    }
    case 145:   /* sched_getscheduler */
        return SCHED_OTHER;
    case 148: { /* sched_rr_get_interval: one timer tick */
        uintptr_t interval = (uintptr_t)frame->rsi;
        if (!paging_user_range_valid(interval, sizeof(struct linux_timespec),
                                     true, false)) {
            return -14;
        }
        struct linux_timespec *value = (struct linux_timespec *)interval;
        uint64_t seconds;
        uint64_t nanoseconds;
        timer_ticks_duration(1, &seconds, &nanoseconds);
        value->seconds = (int64_t)seconds;
        value->nanoseconds = (int64_t)nanoseconds;
        return 0;
    }
    case 203: { /* sched_setaffinity: the mask must include CPU 0 */
        uint64_t length = frame->rsi;
        uintptr_t mask = (uintptr_t)frame->rdx;
        if (length == 0) {
            return -22;
        }
        if (!paging_user_range_valid(mask, 1, false, false)) {
            return -14;
        }
        return (*(const uint8_t *)mask & 1) != 0 ? 0 : -22;
    }
    default: {  /* 204 sched_getaffinity: CPU 0 only, in one long */
        uint64_t length = frame->rsi;
        uintptr_t mask = (uintptr_t)frame->rdx;
        if (length < sizeof(uint64_t) || length % sizeof(uint64_t) != 0) {
            return -22;
        }
        if (!paging_user_range_valid(mask, sizeof(uint64_t), true, false)) {
            return -14;
        }
        *(uint64_t *)mask = 1;
        return sizeof(uint64_t);
    }
    }
}

/* Serial log of a Linux system call OPOS lacks, once per process and
   number, to find what Linux programs need (docs/linux-programs.md). */
static void user_linux_unimplemented(struct user_process *process,
                                     uint64_t number) {
    static uint64_t logged_process[32];
    static uint64_t logged_number[32];
    static size_t logged_next;
    for (size_t i = 0; i < 32; i++) {
        if (logged_process[i] == process->id
            && logged_number[i] == number) {
            return;
        }
    }
    logged_process[logged_next] = process->id;
    logged_number[logged_next] = number;
    logged_next = (logged_next + 1) % 32;
    char line[96] = "OPOS: Linux syscall ";
    size_t used = 20;
    char digits[20];
    size_t count = 0;
    uint64_t value = number;
    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value != 0 && count < sizeof(digits));
    while (count != 0) {
        line[used++] = digits[--count];
    }
    static const char middle[] = " not implemented (";
    for (size_t i = 0; middle[i] != '\0'; i++) {
        line[used++] = middle[i];
    }
    for (size_t i = 0; process->name[i] != '\0' && used + 3 < sizeof(line);
         i++) {
        line[used++] = process->name[i];
    }
    line[used++] = ')';
    line[used++] = '\n';
    line[used] = '\0';
    console_serial_log(line);
}

/*
 * mprotect on pages of the program's loaded segments, as a dynamic
 * linker does for RELRO. A page may lose write or execute permission,
 * or get back what its segment has; never more, and never PROT_NONE.
 * fork maps the child's segments with their original permissions.
 */
static int64_t user_protect_image_pages(struct user_process *process,
                                        uintptr_t address, uint64_t length,
                                        uint64_t protection) {
    size_t page_count = (size_t)(length / PAGE_SIZE
                                 + (length % PAGE_SIZE != 0));
    if ((protection & USER_PROT_READ) == 0) {
        return -22;
    }
    for (int apply = 0; apply < 2; apply++) {
        for (size_t page = 0; page < page_count; page++) {
            uintptr_t page_address = address + page * PAGE_SIZE;
            const struct user_image_segment *segment = NULL;
            for (size_t i = 0; i < process->image_segment_count; i++) {
                const struct user_image_segment *candidate =
                    &process->image_segments[i];
                if (page_address >= candidate->base
                    && page_address - candidate->base
                        < candidate->page_count * PAGE_SIZE) {
                    segment = candidate;
                    break;
                }
            }
            if (segment == NULL) {
                return -12;
            }
            if (((protection & USER_PROT_WRITE) != 0
                 && (segment->flags & ELF_SEGMENT_WRITE) == 0)
                || ((protection & USER_PROT_EXEC) != 0
                    && (segment->flags & ELF_SEGMENT_EXECUTE) == 0)) {
                return -13;
            }
            if (apply == 1) {
                uint64_t flags = PAGING_USER;
                if ((protection & USER_PROT_WRITE) != 0) {
                    flags |= PAGING_WRITABLE;
                }
                if ((protection & USER_PROT_EXEC) == 0) {
                    flags |= PAGING_NO_EXECUTE;
                }
                if (!paging_protect_range(page_address, 1, flags)) {
                    return -12;
                }
            }
        }
    }
    return 0;
}

bool user_linux_syscall_dispatch(void *saved_registers) {
    struct linux_syscall_frame *frame = saved_registers;
    struct user_process *process = scheduler_current_context();
    if (process == NULL || frame == NULL) {
        return false;
    }

    uint64_t number = frame->rax;
    if (number == OPOS_SYSCALL_ABI_VERSION) {
        frame->rax = OPOS_ABI_VERSION;
        return false;
    }
    if (number == OPOS_SYSCALL_USER_INFO) {
        frame->rax = (uint64_t)user_opos_user_info(process,
                                                   (uintptr_t)frame->rdi);
        return false;
    }
    if (number == OPOS_SYSCALL_APP_STORAGE) {
        frame->rax = (uint64_t)user_opos_app_storage(
            process, (uintptr_t)frame->rdi, (size_t)frame->rsi);
        return false;
    }
    if (number == OPOS_SYSCALL_PICK_FILE) {
        frame->rax = (uint64_t)user_opos_pick_file(
            process, (uintptr_t)frame->rdi, (size_t)frame->rsi);
        return false;
    }
    if (number == OPOS_SYSCALL_SAVE_FILE) {
        frame->rax = (uint64_t)user_opos_save_file(process, frame);
        return false;
    }
    if (number >= OPOS_SYSCALL_WINDOW_CREATE
        && number <= OPOS_SYSCALL_WINDOW_TITLE) {
        return user_opos_window(process, frame);
    }
    if (number == OPOS_SYSCALL_NOTIFY) {
        frame->rax = (uint64_t)user_opos_notify(process, frame);
        return false;
    }
    if (number >= OPOS_SYSCALL_SOUND_OPEN
        && number <= OPOS_SYSCALL_SOUND_CLOSE) {
        frame->rax = (uint64_t)user_opos_sound(process, frame);
        return false;
    }
    if (number >= OPOS_SYSCALL_UPDATE_BEGIN
        && number <= OPOS_SYSCALL_UPDATE_BEGIN_OPTIONS) {
        if (!update_call_enter()) {
            frame->rax = (uint64_t)-(int64_t)UPDATE_BUSY;
        } else {
            frame->rax = (uint64_t)user_opos_update(process, frame, number);
            update_call_leave();
        }
        return false;
    }
    if (number >= OPOS_SYSCALL_PACKAGE_CHECK
        && number <= OPOS_SYSCALL_PACKAGE_REMOVE) {
        if (!package_call_enter()) {
            frame->rax = (uint64_t)-(int64_t)PACKAGE_BUSY;
        } else {
            frame->rax = (uint64_t)user_opos_package(process, frame, number);
            package_call_leave();
        }
        return false;
    }
    if (user_linux_socket_syscall(process, frame, number)) {
        return false;
    }
    uint64_t file_descriptor = frame->rdi;
    uintptr_t buffer_address = (uintptr_t)frame->rsi;
    size_t length = (size_t)frame->rdx;

    if (number == 1) {
        if ((file_descriptor == 1 || file_descriptor == 2)
            && !process->descriptors[file_descriptor].used) {
            if (process->descriptors[file_descriptor].closed) {
                frame->rax = (uint64_t)(int64_t)-9;
                return false;
            }
            /* Larger writes are short, which write() may always be. */
            if (length > USER_WRITE_MAX) {
                length = USER_WRITE_MAX;
            }
            if (length != 0
                       && !paging_user_range_valid(buffer_address, length,
                                                   false, false)) {
                frame->rax = (uint64_t)(int64_t)-14;
            } else {
                user_console_write(file_descriptor,
                                   (const char *)buffer_address, length);
                frame->rax = length;
            }
            return false;
        }
        struct user_file_descriptor *file =
            user_file_descriptor(process, file_descriptor);
        if (file != NULL && file->kind == USER_OPEN_FILE_SOCKET
            && length > USER_SOCKET_IO_MAX) {
            length = USER_SOCKET_IO_MAX;
        }
        if (file != NULL && file->kind == USER_OPEN_FILE_VFS
            && length > USER_DISK_IO_MAX) {
            length = USER_DISK_IO_MAX;
        }
        if (file != NULL && file->kind != USER_OPEN_FILE_SOCKET
            && file->kind != USER_OPEN_FILE_VFS
            && length > USER_FILE_IO_MAX) {
            length = USER_FILE_IO_MAX;
        }
        if (file == NULL || !file->writable) {
            frame->rax = (uint64_t)(int64_t)(file != NULL && file->directory
                                             ? -21 : -9);
        } else if (length != 0
                   && !paging_user_range_valid(buffer_address, length, false, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
        } else if (file->kind == USER_OPEN_FILE_DEVICE) {
            frame->rax = (uint64_t)user_device_write(
                file, (const char *)buffer_address, length);
        } else if (file->kind == USER_OPEN_FILE_PIPE_WRITE) {
            frame->rax = (uint64_t)user_pipe_write(
                file, (const uint8_t *)buffer_address, length, true);
        } else if (file->kind == USER_OPEN_FILE_SOCKET) {
            frame->rax = (uint64_t)user_socket_send(
                process, file_descriptor, buffer_address, length, 0, NULL, 0,
                false);
        } else {
            if (file->append) {
                struct vfs_metadata metadata;
                if (!vfs_object_metadata(file->object, &metadata)) {
                    frame->rax = (uint64_t)(int64_t)-5;
                    return false;
                }
                file->offset = metadata.size;
            }
            size_t bytes_written = 0;
            if (!vfs_object_write_at(file->object, file->offset,
                                     (const uint8_t *)buffer_address, length,
                                     &bytes_written)) {
                frame->rax = (uint64_t)(int64_t)-5;
            } else {
                file->offset += bytes_written;
                frame->rax = bytes_written;
            }
        }
        return false;
    }

    if (number == 0) {
        if (file_descriptor == 0 && !process->descriptors[0].used) {
            if (process->descriptors[0].closed) {
                frame->rax = (uint64_t)(int64_t)-9;
                return false;
            }
            /* A larger read returns at most one line, as on a terminal. */
            if (length > USER_READ_MAX) {
                length = USER_READ_MAX;
            }
            if (length != 0
                && !paging_user_range_valid(buffer_address, length, true,
                                            false)) {
                frame->rax = (uint64_t)(int64_t)-14;
                return false;
            }
            frame->rax = (uint64_t)user_console_read(process, buffer_address,
                                                     length);
            return false;
        }
        struct user_file_descriptor *file =
            user_file_descriptor(process, file_descriptor);
        if (file != NULL && file->kind == USER_OPEN_FILE_SOCKET
            && length > USER_SOCKET_IO_MAX) {
            length = USER_SOCKET_IO_MAX;
        }
        /* A larger read returns fewer bytes, which read() may always do. */
        if (file != NULL && file->kind == USER_OPEN_FILE_VFS
            && length > USER_DISK_IO_MAX) {
            length = USER_DISK_IO_MAX;
        }
        if (file != NULL && file->kind != USER_OPEN_FILE_SOCKET
            && file->kind != USER_OPEN_FILE_VFS
            && length > USER_FILE_IO_MAX) {
            length = USER_FILE_IO_MAX;
        }
        if (file == NULL || !file->readable || file->directory) {
            frame->rax = (uint64_t)(int64_t)(file != NULL && file->directory
                                             ? -21 : -9);
        } else if (length != 0
                   && !paging_user_range_valid(buffer_address, length, true, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
        } else if (file->kind == USER_OPEN_FILE_DEVICE) {
            frame->rax = (uint64_t)user_device_read(
                process, file, (uint8_t *)buffer_address, length);
        } else if (file->kind == USER_OPEN_FILE_PIPE_READ) {
            frame->rax = (uint64_t)user_pipe_read(
                file, (uint8_t *)buffer_address, length);
        } else if (file->kind == USER_OPEN_FILE_SOCKET) {
            frame->rax = (uint64_t)user_socket_receive(
                process, file_descriptor, buffer_address, length, 0, NULL,
                NULL, false);
        } else {
            size_t bytes_read = 0;
            if (!vfs_object_read_at(file->object, file->offset,
                                    (uint8_t *)buffer_address, length,
                                    &bytes_read)) {
                frame->rax = (uint64_t)(int64_t)-5;
            } else {
                file->offset += bytes_read;
                frame->rax = bytes_read;
            }
        }
        return false;
    }

    if (number == 2) {
        frame->rax = (uint64_t)user_linux_open_file(
            process, LINUX_AT_FDCWD, (uintptr_t)frame->rdi, frame->rsi);
        return false;
    }

    if (number == 22) {
        frame->rax = (uint64_t)user_linux_pipe(
            process, (uintptr_t)frame->rdi, 0);
        return false;
    }

    if (number == 293) {
        frame->rax = (uint64_t)user_linux_pipe(
            process, (uintptr_t)frame->rdi, frame->rsi);
        return false;
    }

    if (number == 59) {
        int64_t executed = user_linux_execve(process, frame);
        if (executed != 0) {
            frame->rax = (uint64_t)executed;
        }
        return false;
    }

    if (number == 57) {
        frame->rax = (uint64_t)user_linux_fork(process, frame, 0);
        return false;
    }

    if (number == 56) {
        /*
         * clone without CLONE_THREAD makes a process. musl's posix_spawn
         * uses CLONE_VM | CLONE_VFORK with its own stack: its child only
         * reads the parent's memory and reports through a pipe until it
         * calls execve, so a copy of the memory does the same. The parent
         * is not held until then, which callers do not rely on.
         */
        if ((frame->rdi & LINUX_CLONE_THREAD) == 0) {
            frame->rax = (frame->rdi & ~(uint64_t)(LINUX_CLONE_VM
                                                   | LINUX_CLONE_VFORK
                                                   | 0xff)) != 0
                    || (frame->rdi & 0xff) != LINUX_SIGCHLD
                ? (uint64_t)(int64_t)-22
                : (uint64_t)user_linux_fork(process, frame,
                                            (uintptr_t)frame->rsi);
            return false;
        }
        frame->rax = (uint64_t)user_linux_clone_thread(process, frame);
        return false;
    }

    if (number == 202) {
        frame->rax = (uint64_t)user_linux_futex(process, frame);
        return false;
    }

    if (number == 13) {
        uintptr_t action_address = (uintptr_t)frame->rsi;
        uintptr_t old_action_address = (uintptr_t)frame->rdx;
        uint64_t signal_number = frame->rdi;
        if (signal_number == 0 || signal_number > LINUX_SIGNAL_COUNT
            || frame->r10 != LINUX_SIGNAL_SET_SIZE) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else if ((action_address != 0
                    && !paging_user_range_valid(action_address,
                        sizeof(struct linux_signal_action), false, false))
                   || (old_action_address != 0
                       && !paging_user_range_valid(old_action_address,
                           sizeof(struct linux_signal_action), true, false))) {
            frame->rax = (uint64_t)(int64_t)-14;
        } else if (action_address != 0
                   && (signal_number == LINUX_SIGKILL
                       || signal_number == LINUX_SIGSTOP)) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else {
            struct linux_signal_action *slot =
                &process->signal_actions[signal_number - 1];
            if (old_action_address != 0) {
                *(struct linux_signal_action *)old_action_address = *slot;
            }
            if (action_address != 0) {
                const struct linux_signal_action *requested =
                    (const struct linux_signal_action *)action_address;
                const uint64_t supported = LINUX_SA_RESTORER
                    | LINUX_SA_ONSTACK
                    | LINUX_SA_RESTART | LINUX_SA_NODEFER
                    | LINUX_SA_RESETHAND | LINUX_SA_SIGINFO;
                if ((requested->flags & ~supported) != 0
                    || (requested->handler > LINUX_SIG_IGN
                        && (!paging_user_range_valid(requested->handler, 1,
                                                     false, true)
                            || (requested->flags & LINUX_SA_RESTORER) == 0
                            || !paging_user_range_valid(requested->restorer, 1,
                                                        false, true)))) {
                    frame->rax = (uint64_t)(int64_t)-22;
                    return false;
                }
                *slot = *requested;
                slot->mask &= ~((1ULL << (LINUX_SIGKILL - 1))
                                | (1ULL << (LINUX_SIGSTOP - 1)));
            }
            frame->rax = 0;
        }
        return false;
    }

    if (number == 15) {
        struct user_thread *thread = user_current_thread(process);
        if (thread == NULL || user_linux_signal_return(thread, frame) != 0) {
            frame->rax = 128 + 11; /* a bad frame ends it, as SIGSEGV */
            return true;
        }
        return false;
    }

    if (number == 131) {
        struct user_thread *thread = user_current_thread(process);
        frame->rax = (uint64_t)(thread == NULL ? -22
            : user_linux_sigaltstack(thread, (uintptr_t)frame->rdi,
                                     (uintptr_t)frame->rsi));
        return false;
    }

    /* umask: kept and reported; FAT has no permission bits to apply. */
    if (number == 95) {
        frame->rax = process->file_mode_mask;
        process->file_mode_mask = (uint32_t)frame->rdi & 0777;
        return false;
    }

    if (number == 200 || number == 234) {
        uint64_t thread_id = number == 234 ? frame->rsi : frame->rdi;
        uint64_t signal_number = number == 234 ? frame->rdx : frame->rsi;
        /* tgkill may reach a thread of another process, under kill's
           rules (user_may_signal). */
        struct user_process *receiver = process;
        if (number == 234 && frame->rdi != process->id) {
            receiver = user_running_process(frame->rdi);
            if (receiver == NULL) {
                frame->rax = (uint64_t)(int64_t)-3;
                return false;
            }
            if (!user_may_signal(process, receiver)) {
                frame->rax = (uint64_t)(int64_t)-1;
                return false;
            }
        }
        struct user_thread *target = NULL;
        for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY; i++) {
            if (user_threads[i].active && user_threads[i].process == receiver
                && user_threads[i].id == thread_id) {
                target = &user_threads[i];
                break;
            }
        }
        if (signal_number > LINUX_SIGNAL_COUNT) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else if (target == NULL) {
            frame->rax = (uint64_t)(int64_t)-3;
        } else {
            if (signal_number != 0) {
                __atomic_fetch_or(&target->pending_signals,
                                  1ULL << (signal_number - 1),
                                  __ATOMIC_RELAXED);
            }
            frame->rax = 0;
        }
        return false;
    }

    if (number == 14) {
        struct user_thread *thread = user_current_thread(process);
        uintptr_t set_address = (uintptr_t)frame->rsi;
        uintptr_t old_address = (uintptr_t)frame->rdx;
        if (thread == NULL || frame->r10 != LINUX_SIGNAL_SET_SIZE
            || frame->rdi > LINUX_SIG_SETMASK) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else if ((set_address != 0
                    && !paging_user_range_valid(set_address,
                                                LINUX_SIGNAL_SET_SIZE,
                                                false, false))
                   || (old_address != 0
                       && !paging_user_range_valid(old_address,
                                                   LINUX_SIGNAL_SET_SIZE,
                                                   true, false))) {
            frame->rax = (uint64_t)(int64_t)-14;
        } else {
            uint64_t previous = thread->signal_mask;
            if (old_address != 0) {
                *(uint64_t *)old_address = previous;
            }
            if (set_address != 0) {
                uint64_t requested = *(const uint64_t *)set_address;
                if (frame->rdi == LINUX_SIG_BLOCK) {
                    thread->signal_mask |= requested;
                } else if (frame->rdi == LINUX_SIG_UNBLOCK) {
                    thread->signal_mask &= ~requested;
                } else {
                    thread->signal_mask = requested;
                }
                thread->signal_mask &= ~((1ULL << (9 - 1))
                                         | (1ULL << (19 - 1)));
            }
            frame->rax = 0;
        }
        return false;
    }

    if (number == 218) {
        struct user_thread *thread = user_current_thread(process);
        uintptr_t address = (uintptr_t)frame->rdi;
        if (thread == NULL || (address != 0
            && !paging_user_range_valid(address, sizeof(uint32_t),
                                        true, false))) {
            frame->rax = (uint64_t)(int64_t)-14;
        } else {
            thread->clear_child_tid = address;
            frame->rax = thread->id;
        }
        return false;
    }

    if (number == 273) {
        struct user_thread *thread = user_current_thread(process);
        if (thread == NULL || frame->rsi != 3 * sizeof(uintptr_t)) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else if (frame->rdi != 0
                   && !paging_user_range_valid((uintptr_t)frame->rdi,
                                               (size_t)frame->rsi,
                                               false, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
        } else {
            thread->robust_list = (uintptr_t)frame->rdi;
            frame->rax = 0;
        }
        return false;
    }

    if (number == 274) {
        struct user_thread *thread = user_current_thread(process);
        if (thread == NULL || (frame->rdi != 0 && frame->rdi != thread->id)) {
            frame->rax = (uint64_t)(int64_t)-3;
        } else if (!paging_user_range_valid((uintptr_t)frame->rsi,
                                            sizeof(uintptr_t), true, false)
                   || !paging_user_range_valid((uintptr_t)frame->rdx,
                                               sizeof(size_t), true, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
        } else {
            *(uintptr_t *)(uintptr_t)frame->rsi = thread->robust_list;
            *(size_t *)(uintptr_t)frame->rdx = 3 * sizeof(uintptr_t);
            frame->rax = 0;
        }
        return false;
    }

    /* wait4. Processes never stop, so WUNTRACED and WCONTINUED change
       nothing; the resource usage reported is zero. */
    if (number == 61) {
        const uint64_t known_options = 1 /* WNOHANG */ | 2 /* WUNTRACED */
            | 8 /* WCONTINUED */ | 0x20000000 /* __WNOTHREAD */
            | 0x40000000 /* __WALL */ | 0x80000000 /* __WCLONE */;
        const size_t rusage_size = 144;
        if ((frame->rdx & ~known_options) != 0) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else if ((frame->rsi != 0
                    && !paging_user_range_valid((uintptr_t)frame->rsi,
                                                sizeof(uint32_t), true,
                                                false))
                   || (frame->r10 != 0
                       && !paging_user_range_valid((uintptr_t)frame->r10,
                                                   rusage_size, true,
                                                   false))) {
            frame->rax = (uint64_t)(int64_t)-14;
        } else {
            frame->rax = (uint64_t)user_wait_linux_child(
                process, (int64_t)frame->rdi,
                (uint32_t *)(uintptr_t)frame->rsi, (frame->rdx & 1) != 0);
            if ((int64_t)frame->rax > 0 && frame->r10 != 0) {
                uint8_t *usage = (uint8_t *)(uintptr_t)frame->r10;
                for (size_t i = 0; i < rusage_size; i++) {
                    usage[i] = 0;
                }
            }
        }
        return false;
    }

    if (number == 257) {
        frame->rax = (uint64_t)user_linux_open_file(
            process, (int64_t)frame->rdi, (uintptr_t)frame->rsi, frame->rdx);
        return false;
    }

    if (number == 3) {
        frame->rax = (uint64_t)user_close_descriptor(process,
                                                     file_descriptor);
        return false;
    }

    if (number == 32) {
        frame->rax = (uint64_t)user_duplicate_descriptor(
            process, frame->rdi, 0, false, false, false);
        return false;
    }

    if (number == 33) {
        frame->rax = (uint64_t)user_duplicate_descriptor(
            process, frame->rdi, frame->rsi, true, false, false);
        return false;
    }

    if (number == 292) {
        if ((frame->rdx & ~((uint64_t)LINUX_O_CLOEXEC)) != 0) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else {
            frame->rax = (uint64_t)user_duplicate_descriptor(
                process, frame->rdi, frame->rsi, true,
                (frame->rdx & LINUX_O_CLOEXEC) != 0, true);
        }
        return false;
    }

    if (number == 4 || number == 6) {
        frame->rax = (uint64_t)user_linux_stat_path(
            process, LINUX_AT_FDCWD, (uintptr_t)frame->rdi,
            (uintptr_t)frame->rsi, number == 4);
        return false;
    }

    if (number == 5) {
        frame->rax = (uint64_t)user_linux_fstat(
            process, frame->rdi, (uintptr_t)frame->rsi);
        return false;
    }

    if (number == 8) {
        struct user_file_descriptor *file =
            user_file_descriptor(process, file_descriptor);
        if (file == NULL || frame->rdx > 2) {
            frame->rax = (uint64_t)(int64_t)(file == NULL ? -9 : -22);
            return false;
        }
        if (file->kind == USER_OPEN_FILE_DEVICE
            && !user_device_generated((enum user_device)file->device)) {
            frame->rax = 0;
            return false;
        }
        if (file->kind == USER_OPEN_FILE_DEVICE) {
            char text[USER_GENERATED_CAPACITY];
            int64_t base = frame->rdx == 0 ? 0
                : frame->rdx == 1 ? (int64_t)file->offset
                : (int64_t)user_device_text(
                      process, (enum user_device)file->device, text);
            int64_t target = base + (int64_t)frame->rsi;
            if (target < 0) {
                frame->rax = (uint64_t)(int64_t)-22;
            } else {
                file->offset = (size_t)target;
                frame->rax = (uint64_t)target;
            }
            return false;
        }
        if (file->kind != USER_OPEN_FILE_VFS) {
            frame->rax = (uint64_t)(int64_t)-29;
            return false;
        }
        if (file->directory && frame->rdx == 2) {
            frame->rax = (uint64_t)(int64_t)-22;
            return false;
        }
        size_t base = 0;
        if (frame->rdx == 1) {
            base = file->offset;
        } else if (frame->rdx == 2) {
            struct vfs_metadata metadata;
            if (!vfs_object_metadata(file->object, &metadata)) {
                frame->rax = (uint64_t)(int64_t)-5;
                return false;
            }
            base = metadata.size;
        }
        int64_t displacement = (int64_t)frame->rsi;
        size_t new_offset;
        if (displacement < 0) {
            uint64_t magnitude = (uint64_t)(-(displacement + 1)) + 1;
            if (magnitude > base) {
                frame->rax = (uint64_t)(int64_t)-22;
                return false;
            }
            new_offset = base - (size_t)magnitude;
        } else {
            if ((uint64_t)displacement > UINT32_MAX - base) {
                frame->rax = (uint64_t)(int64_t)-22;
                return false;
            }
            new_offset = base + (size_t)displacement;
        }
        file->offset = new_offset;
        frame->rax = new_offset;
        return false;
    }

    /* writev: one write per buffer, stopping at a short write, so each
       buffer gets write()'s limits and short counts. */
    if (number == 20) {
        uint64_t descriptor = frame->rdi;
        uintptr_t vector = (uintptr_t)frame->rsi;
        uint64_t count = frame->rdx;
        if (count == 0 || count > USER_IOV_MAX) {
            frame->rax = (uint64_t)(int64_t)-22;
            return false;
        }
        if (!paging_user_range_valid(vector,
                                     count * sizeof(struct linux_iovec),
                                     false, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
            return false;
        }
        struct linux_iovec iovecs[USER_IOV_MAX];
        for (uint64_t i = 0; i < count; i++) {
            iovecs[i] = ((const struct linux_iovec *)vector)[i];
        }
        int64_t total = 0;
        for (uint64_t i = 0; i < count; i++) {
            uint64_t done = 0;
            while (done < iovecs[i].length) {
                frame->rax = 1;
                frame->rdi = descriptor;
                frame->rsi = iovecs[i].base + done;
                frame->rdx = iovecs[i].length - done;
                (void)user_linux_syscall_dispatch(frame);
                int64_t put = (int64_t)frame->rax;
                if (put <= 0) {
                    frame->rax = (uint64_t)(total != 0 ? total : put);
                    return false;
                }
                done += (uint64_t)put;
                total += put;
            }
        }
        frame->rax = (uint64_t)total;
        return false;
    }

    /* pread64 and pwrite64: at an offset, without moving the file's. */
    if (number == 17 || number == 18) {
        struct user_file_descriptor *file =
            user_file_descriptor(process, frame->rdi);
        if (file == NULL) {
            frame->rax = (uint64_t)(int64_t)-9;
            return false;
        }
        if (file->kind != USER_OPEN_FILE_VFS) {
            frame->rax = (uint64_t)(int64_t)-29;
            return false;
        }
        if ((int64_t)frame->r10 < 0 || frame->r10 > UINT32_MAX) {
            frame->rax = (uint64_t)(int64_t)-22;
            return false;
        }
        size_t saved_offset = file->offset;
        bool saved_append = file->append;
        file->offset = (size_t)frame->r10;
        file->append = false; /* pwrite writes at the offset, as on Linux
                                 without O_APPEND semantics for pwrite */
        frame->rax = number == 17 ? 0 : 1;
        (void)user_linux_syscall_dispatch(frame);
        file->offset = saved_offset;
        file->append = saved_append;
        return false;
    }

    /*
     * chmod, fchmod, fchmodat, chown, fchown, lchown, fchownat: FAT keeps
     * no owners or modes, so these succeed without effect when the
     * program may write the file (sqlite3 calls fchown as "root").
     */
    if (number == 91 || number == 93) {
        struct user_file_descriptor *file =
            user_file_descriptor(process, frame->rdi);
        frame->rax = (uint64_t)(int64_t)(file == NULL ? -9 : 0);
        return false;
    }
    if (number == 90 || number == 92 || number == 94 || number == 268
        || number == 260) {
        bool at = number == 268 || number == 260;
        char path[USER_FILE_PATH_CAPACITY];
        size_t path_length;
        int64_t resolved = user_resolve_file_path(
            process, at ? (int64_t)frame->rdi : LINUX_AT_FDCWD,
            at ? (uintptr_t)frame->rsi : (uintptr_t)frame->rdi, path,
            &path_length);
        struct vfs_metadata metadata;
        if (resolved != 0) {
            frame->rax = (uint64_t)resolved;
        } else if (!vfs_stat(path, path_length, &metadata)) {
            frame->rax = (uint64_t)(int64_t)-2;
        } else if (!user_path_allowed(process, path, path_length,
                                      PERMISSION_WRITE)) {
            frame->rax = (uint64_t)(int64_t)-1;
        } else {
            frame->rax = 0;
        }
        return false;
    }

    /* fsync, fdatasync: every write already reaches the disk. */
    if (number == 74 || number == 75) {
        frame->rax = (uint64_t)(int64_t)(
            user_file_descriptor(process, frame->rdi) != NULL ? 0 : -9);
        return false;
    }

    /* access and faccessat: whether path exists and this program may use
       it that way (W_OK needs write permission; X_OK and R_OK need read). */
    if (number == 21 || number == 269 || number == 439) {
        int64_t directory = number == 21 ? LINUX_AT_FDCWD
                                         : (int64_t)frame->rdi;
        uintptr_t path_address = number == 21 ? (uintptr_t)frame->rdi
                                               : (uintptr_t)frame->rsi;
        uint64_t mode = number == 21 ? frame->rsi : frame->rdx;
        char path[USER_FILE_PATH_CAPACITY];
        size_t path_length;
        int64_t resolved = user_resolve_file_path(
            process, directory, path_address, path, &path_length);
        if (resolved != 0) {
            frame->rax = (uint64_t)resolved;
            return false;
        }
        struct vfs_metadata metadata;
        enum user_device device = user_device_for_path(path, path_length);
        /* /proc and /proc/self exist for readlink("/proc/self/exe"):
           SDL checks for /proc before it asks. */
        static const char proc[] = "/proc/self";
        bool is_proc = (path_length == 5 || path_length == 10)
            && (mode & 2) == 0;
        for (size_t i = 0; is_proc && i < path_length; i++) {
            is_proc = path[i] == proc[i];
        }
        if (is_proc) {
            frame->rax = 0;
        } else if (device != USER_DEVICE_NONE) {
            frame->rax = (uint64_t)(int64_t)(
                user_device_generated(device) && (mode & 2) != 0 ? -13 : 0);
        } else if (!user_path_allowed(process, path, path_length,
                                      PERMISSION_READ)
                   && !user_path_leads_to_own(process, path, path_length)) {
            frame->rax = (uint64_t)(int64_t)-13;
        } else if (!vfs_stat(path, path_length, &metadata)) {
            frame->rax = (uint64_t)(int64_t)-2;
        } else if ((mode & 2) != 0
                   && !user_path_allowed(process, path, path_length,
                                         PERMISSION_WRITE)) {
            frame->rax = (uint64_t)(int64_t)-13;
        } else {
            frame->rax = 0;
        }
        return false;
    }

    /*
     * ioctl: the console (descriptors 0-2 not redirected, a copy of one,
     * or /dev/tty) is a terminal, so isatty() is true and a program like
     * Lua or sqlite3 starts its prompt. Its termios settings drive
     * user_console_read. Everything else is not a terminal (ENOTTY).
     */
    if (number == 16) {
        uint64_t descriptor = frame->rdi;
        uint64_t request = frame->rsi;
        uintptr_t argument = (uintptr_t)frame->rdx;
        bool console = user_descriptor_console(process, descriptor);
        if (!console) {
            struct user_file_descriptor *file =
                user_file_descriptor(process, descriptor);
            if (file == NULL) {
                frame->rax = (uint64_t)(int64_t)-9;
                return false;
            }
            if (request == 0x5421) {
                /* FIONBIO: the same as fcntl(F_SETFL, O_NONBLOCK), which
                   is how OpenTTD makes its sockets non-blocking. */
                if (!paging_user_range_valid(argument, sizeof(int32_t),
                                             false, false)) {
                    frame->rax = (uint64_t)(int64_t)-14;
                    return false;
                }
                file->nonblocking = *(const int32_t *)argument != 0;
                frame->rax = 0;
                return false;
            }
            frame->rax = (uint64_t)(int64_t)-25;
            return false;
        }
        if (request == 0x5401) { /* TCGETS */
            if (!paging_user_range_valid(argument, LINUX_TERMIOS_SIZE, true,
                                         false)) {
                frame->rax = (uint64_t)(int64_t)-14;
                return false;
            }
            *(struct linux_termios *)argument = user_tty;
            frame->rax = 0;
            return false;
        }
        if (request >= 0x5402 && request <= 0x5404) {
            /* TCSETS, TCSETSW (after output: it is written at once) and
               TCSETSF (also drops typed input not yet read). */
            if (!paging_user_range_valid(argument, LINUX_TERMIOS_SIZE, false,
                                         false)) {
                frame->rax = (uint64_t)(int64_t)-14;
                return false;
            }
            user_tty = *(const struct linux_termios *)argument;
            if (request == 0x5404 && console_input != NULL) {
                char discarded;
                while (console_input(&discarded, 0) == 1) {
                }
            }
            frame->rax = 0;
            return false;
        }
        if (request == 0x5413) { /* TIOCGWINSZ */
            if (!paging_user_range_valid(argument, 8, true, false)) {
                frame->rax = (uint64_t)(int64_t)-14;
                return false;
            }
            uint16_t *size = (uint16_t *)argument;
            size[0] = user_tty_rows;
            size[1] = user_tty_columns;
            size[2] = 0;
            size[3] = 0;
            frame->rax = 0;
            return false;
        }
        if (request == 0x541b || request == 0x540f || request == 0x5429) {
            /* FIONREAD; TIOCGPGRP and TIOCGSID: the process is its own
               group and session. */
            if (!paging_user_range_valid(argument, sizeof(int32_t), true,
                                         false)) {
                frame->rax = (uint64_t)(int64_t)-14;
                return false;
            }
            *(int32_t *)argument = request == 0x541b
                ? (int32_t)(console_pending != NULL ? console_pending() : 0)
                : (int32_t)process->id;
            frame->rax = 0;
            return false;
        }
        if (request == 0x5409 || request == 0x540a || request == 0x540b
            || request == 0x5410 || request == 0x5414) {
            /* TCSBRK (drain), TCXONC, TCFLSH, TIOCSPGRP, TIOCSWINSZ */
            if (request == 0x540b && frame->rdx != 1
                && console_input != NULL) {
                char discarded;
                while (console_input(&discarded, 0) == 1) {
                }
            }
            frame->rax = 0;
            return false;
        }
        frame->rax = (uint64_t)(int64_t)-25;
        return false;
    }

    /* readv: one read per buffer. After the first bytes from a terminal,
       pipe or socket it stops, so it never waits for more. */
    if (number == 19) {
        uint64_t descriptor = frame->rdi;
        uintptr_t vector = (uintptr_t)frame->rsi;
        uint64_t count = frame->rdx;
        if (count == 0 || count > USER_IOV_MAX) {
            frame->rax = (uint64_t)(int64_t)-22;
            return false;
        }
        if (!paging_user_range_valid(vector,
                                     count * sizeof(struct linux_iovec),
                                     false, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
            return false;
        }
        struct linux_iovec iovecs[USER_IOV_MAX];
        for (uint64_t i = 0; i < count; i++) {
            iovecs[i] = ((const struct linux_iovec *)vector)[i];
        }
        struct user_file_descriptor *file =
            user_file_descriptor(process, descriptor);
        bool stream = file == NULL || file->kind != USER_OPEN_FILE_VFS;
        int64_t total = 0;
        for (uint64_t i = 0; i < count; i++) {
            if (iovecs[i].length == 0) {
                continue;
            }
            frame->rax = 0;
            frame->rdi = descriptor;
            frame->rsi = iovecs[i].base;
            frame->rdx = iovecs[i].length;
            (void)user_linux_syscall_dispatch(frame);
            int64_t got = (int64_t)frame->rax;
            if (got < 0) {
                if (total == 0) {
                    total = got;
                }
                break;
            }
            total += got;
            if ((uint64_t)got < iovecs[i].length || got == 0 || stream) {
                break;
            }
        }
        frame->rax = (uint64_t)total;
        return false;
    }

    if (number == 217) {
        frame->rax = (uint64_t)user_linux_getdents64(
            process, frame->rdi, (uintptr_t)frame->rsi, (size_t)frame->rdx);
        return false;
    }

    if (number == 262) {
        if ((frame->r10 & ~(uint64_t)LINUX_AT_SYMLINK_NOFOLLOW) != 0) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else {
            frame->rax = (uint64_t)user_linux_stat_path(
                process, (int64_t)frame->rdi, (uintptr_t)frame->rsi,
                (uintptr_t)frame->rdx,
                (frame->r10 & LINUX_AT_SYMLINK_NOFOLLOW) == 0);
        }
        return false;
    }

    /* getrusage: OPOS does not count CPU time or faults per process
       yet, so every field is 0. */
    if (number == 98) {
        int64_t who = (int64_t)frame->rdi;
        if (who != 0 && who != -1 && who != 1) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else if (!paging_user_range_valid((uintptr_t)frame->rsi, 144, true,
                                            false)) {
            frame->rax = (uint64_t)(int64_t)-14;
        } else {
            for (size_t i = 0; i < 144; i++) {
                ((uint8_t *)(uintptr_t)frame->rsi)[i] = 0;
            }
            frame->rax = 0;
        }
        return false;
    }

    /* utime, utimes, futimesat, utimensat: FAT keeps no times OPOS
       reports, so these check the file (or descriptor) and change
       nothing. Wine sets times on every file it installs. */
    if (number == 132 || number == 235 || number == 261 || number == 280) {
        int64_t directory = LINUX_AT_FDCWD;
        uintptr_t path_address = (uintptr_t)frame->rdi;
        bool follow = true;
        if (number == 261 || number == 280) {
            directory = (int64_t)frame->rdi;
            path_address = (uintptr_t)frame->rsi;
        }
        if (number == 280) {
            if ((frame->r10 & ~(uint64_t)LINUX_AT_SYMLINK_NOFOLLOW) != 0) {
                frame->rax = (uint64_t)(int64_t)-22;
                return false;
            }
            follow = (frame->r10 & LINUX_AT_SYMLINK_NOFOLLOW) == 0;
        }
        if (number == 280 && path_address == 0) {
            /* futimens: the descriptor itself. */
            frame->rax = directory >= 0 && directory <= 2
                    && !process->descriptors[directory].used
                    && !process->descriptors[directory].closed
                ? 0
                : user_file_descriptor(process, (uint64_t)directory) != NULL
                    ? 0 : (uint64_t)(int64_t)-9;
            return false;
        }
        char path[USER_FILE_PATH_CAPACITY];
        size_t path_length;
        int64_t copied = user_resolve_path(process, directory, path_address,
                                           path, &path_length, follow);
        struct vfs_metadata metadata;
        if (copied != 0) {
            frame->rax = (uint64_t)copied;
        } else if (user_device_for_path(path, path_length)
                   != USER_DEVICE_NONE) {
            frame->rax = 0;
        } else if (!user_path_allowed(process, path, path_length,
                                      PERMISSION_WRITE)) {
            frame->rax = (uint64_t)(int64_t)-13;
        } else {
            frame->rax = vfs_stat(path, path_length, &metadata)
                ? 0 : (uint64_t)(int64_t)-2;
        }
        return false;
    }

    if (number == 76) {
        frame->rax = (uint64_t)user_linux_truncate_path(
            process, (uintptr_t)frame->rdi, frame->rsi);
        return false;
    }

    if (number == 77) {
        frame->rax = (uint64_t)user_linux_truncate_descriptor(
            process, frame->rdi, frame->rsi);
        return false;
    }

    if (number == 79) {
        frame->rax = (uint64_t)user_linux_get_current_directory(
            process, (uintptr_t)frame->rdi, (size_t)frame->rsi);
        return false;
    }

    if (number == 80) {
        frame->rax = (uint64_t)user_linux_change_directory(
            process, LINUX_AT_FDCWD, (uintptr_t)frame->rdi);
        return false;
    }

    if (number == 81) {
        frame->rax = (uint64_t)user_linux_change_directory_to(process,
                                                              frame->rdi);
        return false;
    }

    if (number == 137) {
        frame->rax = (uint64_t)user_linux_statfs(
            process, (uintptr_t)frame->rdi, (uintptr_t)frame->rsi);
        return false;
    }

    if (number == 138) {
        frame->rax = (uint64_t)(user_file_descriptor(process, frame->rdi)
                                    != NULL
                                ? user_fill_statfs((uintptr_t)frame->rsi)
                                : -9);
        return false;
    }

    if (number == 82) {
        frame->rax = (uint64_t)user_linux_rename(
            process, LINUX_AT_FDCWD, (uintptr_t)frame->rdi,
            LINUX_AT_FDCWD, (uintptr_t)frame->rsi);
        return false;
    }

    if (number == 83) {
        frame->rax = (uint64_t)user_linux_make_directory(
            process, LINUX_AT_FDCWD, (uintptr_t)frame->rdi);
        return false;
    }

    if (number == 84) {
        frame->rax = (uint64_t)user_linux_remove(
            process, LINUX_AT_FDCWD, (uintptr_t)frame->rdi, true);
        return false;
    }

    if (number == 87) {
        frame->rax = (uint64_t)user_linux_remove(
            process, LINUX_AT_FDCWD, (uintptr_t)frame->rdi, false);
        return false;
    }

    if (number == 258) {
        frame->rax = (uint64_t)user_linux_make_directory(
            process, (int64_t)frame->rdi, (uintptr_t)frame->rsi);
        return false;
    }

    if (number == 263) {
        if (frame->rdx != 0 && frame->rdx != LINUX_AT_REMOVEDIR) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else {
            frame->rax = (uint64_t)user_linux_remove(
                process, (int64_t)frame->rdi, (uintptr_t)frame->rsi,
                frame->rdx == LINUX_AT_REMOVEDIR);
        }
        return false;
    }

    if (number == 264) {
        frame->rax = (uint64_t)user_linux_rename(
            process, (int64_t)frame->rdi, (uintptr_t)frame->rsi,
            (int64_t)frame->rdx, (uintptr_t)frame->r10);
        return false;
    }

    if (number == 316) {
        if (frame->r8 != 0) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else {
            frame->rax = (uint64_t)user_linux_rename(
                process, (int64_t)frame->rdi, (uintptr_t)frame->rsi,
                (int64_t)frame->rdx, (uintptr_t)frame->r10);
        }
        return false;
    }

    if (number == 39) {
        frame->rax = process->id;
        return false;
    }

    /* setxattr ... fremovexattr: FAT keeps no extended attributes, so
       ENOTSUP, as Linux answers on such file systems (Wine then keeps
       DOS attributes without them). */
    if (number >= 188 && number <= 199) {
        frame->rax = (uint64_t)(int64_t)-95;
        return false;
    }

    /* symlink and symlinkat: a Cygwin-style link file (vfs_create_link).
       The target is stored as given, unresolved. */
    if (number == 88 || number == 266) {
        uintptr_t target_address = (uintptr_t)frame->rdi;
        int64_t directory = number == 266 ? (int64_t)frame->rsi
                                          : LINUX_AT_FDCWD;
        uintptr_t link_address = number == 266 ? (uintptr_t)frame->rdx
                                               : (uintptr_t)frame->rsi;
        char target[USER_FILE_PATH_CAPACITY];
        size_t target_length;
        char path[USER_FILE_PATH_CAPACITY];
        size_t path_length;
        int64_t result = user_copy_file_path(target_address, target,
                                             &target_length);
        if (result == 0 && target_length > VFS_LINK_TARGET_MAX) {
            result = -36;
        }
        if (result == 0) {
            result = user_resolve_path(process, directory, link_address,
                                       path, &path_length, false);
        }
        struct vfs_metadata metadata;
        if (result != 0) {
        } else if (!user_path_allowed(process, path, path_length,
                                      PERMISSION_WRITE)) {
            result = -13;
        } else if (vfs_stat(path, path_length, &metadata)) {
            result = -17;
        } else if (vfs_path_read_only(path, path_length)) {
            result = -30;
        } else if (!vfs_create_link(path, path_length, target,
                                    target_length)) {
            result = -2;
        }
        frame->rax = (uint64_t)result;
        return false;
    }

    /* readlink and readlinkat: a link's target (vfs_read_link); a path
       that exists but is not a link gives EINVAL. /proc/self/exe names
       the program file, which musl's dynamic linker reads to expand
       $ORIGIN. */
    if (number == 89 || number == 267) {
        int64_t directory = number == 267 ? (int64_t)frame->rdi : -100;
        uintptr_t path_address = number == 267 ? (uintptr_t)frame->rsi
                                               : (uintptr_t)frame->rdi;
        uintptr_t buffer = number == 267 ? (uintptr_t)frame->rdx
                                         : (uintptr_t)frame->rsi;
        int64_t size = number == 267 ? (int64_t)frame->r10
                                     : (int64_t)frame->rdx;
        char path[USER_FILE_PATH_CAPACITY];
        size_t path_length = 0;
        int64_t resolved = user_resolve_path(process, directory,
                                             path_address, path,
                                             &path_length, false);
        static const char self_exe[] = "/proc/self/exe";
        bool is_self = resolved == 0
            && path_length == sizeof(self_exe) - 1;
        for (size_t i = 0; is_self && i < path_length; i++) {
            is_self = path[i] == self_exe[i];
        }
        /* /proc and /proc/self are directories, not links: musl's
           realpath("/proc/self/exe") reads each prefix as a link first. */
        bool is_proc_dir = resolved == 0
            && (path_length == 5 || path_length == 10);
        for (size_t i = 0; is_proc_dir && i < path_length; i++) {
            is_proc_dir = path[i] == self_exe[i];
        }
        struct vfs_metadata metadata;
        if (resolved != 0) {
            frame->rax = (uint64_t)resolved;
        } else if (size <= 0 || is_proc_dir) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else if (!is_self) {
            char target[VFS_LINK_TARGET_MAX + 1];
            size_t target_length;
            if (!user_path_allowed(process, path, path_length,
                                   PERMISSION_READ)
                && !user_path_leads_to_own(process, path, path_length)) {
                frame->rax = (uint64_t)(int64_t)-13;
            } else if (vfs_read_link(path, path_length, target,
                                     sizeof(target), &target_length)) {
                size_t copied = target_length < (size_t)size
                    ? target_length : (size_t)size;
                if (!paging_user_range_valid(buffer, copied, true, false)) {
                    frame->rax = (uint64_t)(int64_t)-14;
                } else {
                    for (size_t i = 0; i < copied; i++) {
                        ((char *)buffer)[i] = target[i];
                    }
                    frame->rax = copied;
                }
            } else {
                frame->rax = (uint64_t)(int64_t)(
                    vfs_stat(path, path_length, &metadata) ? -22 : -2);
            }
        } else if (process->exe_path_length == 0) {
            frame->rax = (uint64_t)(int64_t)-2;
        } else {
            size_t copied = process->exe_path_length < (size_t)size
                ? process->exe_path_length : (size_t)size;
            if (!paging_user_range_valid(buffer, copied, true, false)) {
                frame->rax = (uint64_t)(int64_t)-14;
            } else {
                for (size_t i = 0; i < copied; i++) {
                    ((char *)buffer)[i] = process->exe_path[i];
                }
                frame->rax = copied;
            }
        }
        return false;
    }

    /* rt_sigsuspend: waits with the given mask until a signal it does
       not block arrives; the old mask comes back after the handler. */
    if (number == 130) {
        struct user_thread *thread = user_current_thread(process);
        if (frame->rsi != LINUX_SIGNAL_SET_SIZE) {
            frame->rax = (uint64_t)(int64_t)-22;
            return false;
        }
        if (thread == NULL
            || !paging_user_range_valid((uintptr_t)frame->rdi,
                                        sizeof(uint64_t), false, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
            return false;
        }
        uint64_t mask = *(const uint64_t *)(uintptr_t)frame->rdi
            & ~((1ULL << (LINUX_SIGKILL - 1))
                | (1ULL << (LINUX_SIGSTOP - 1)));
        thread->suspend_mask = thread->signal_mask;
        thread->suspend_restore = true;
        thread->signal_mask = mask;
        for (;;) {
            uint64_t now = timer_ticks();
            if ((__atomic_load_n(&thread->pending_signals, __ATOMIC_RELAXED)
                 & ~mask) != 0 || process->kill_requested) {
                break;
            }
            /* An interrupted task (being ended) returns at once. */
            if (!scheduler_sleep_until(now + 1) || timer_ticks() <= now) {
                break;
            }
        }
        frame->rax = (uint64_t)(int64_t)-4;
        return false;
    }

    /* sysinfo: uptime, memory in pages of 4 KiB, process count. */
    if (number == 99) {
        struct linux_sysinfo {
            int64_t uptime;
            uint64_t loads[3];
            uint64_t total_ram, free_ram, shared_ram, buffer_ram;
            uint64_t total_swap, free_swap;
            uint16_t procs;
            uint16_t pad;
            uint32_t pad2;
            uint64_t total_high, free_high;
            uint32_t mem_unit;
            char reserved[4];
        };
        _Static_assert(sizeof(struct linux_sysinfo) == 112,
                       "Linux struct sysinfo layout");
        if (!paging_user_range_valid((uintptr_t)frame->rdi,
                                     sizeof(struct linux_sysinfo), true,
                                     false)) {
            frame->rax = (uint64_t)(int64_t)-14;
            return false;
        }
        struct linux_sysinfo info = {0};
        info.uptime = (int64_t)(timer_ticks() / USER_CLOCK_TICKS_PER_SECOND);
        info.total_ram = memory_total_pages();
        info.free_ram = memory_free_pages();
        for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY; i++) {
            if (process_slots[i].state == USER_PROCESS_RUNNING) {
                info.procs++;
            }
        }
        info.mem_unit = 4096;
        *(struct linux_sysinfo *)(uintptr_t)frame->rdi = info;
        frame->rax = 0;
        return false;
    }

    if (number == 62) {
        frame->rax = (uint64_t)user_linux_kill(process, (int64_t)frame->rdi,
                                               frame->rsi);
        return false;
    }

    /* getppid: the process that forked or spawned this one; 1 for a
       program started by OPOS itself. */
    if (number == 110) {
        uint64_t parent = 1;
        for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY - 1; i++) {
            if (child_jobs[i].state == USER_CHILD_RUNNING
                && child_jobs[i].process_id == process->id
                && user_running_process(child_jobs[i].parent_process_id)
                    != NULL) {
                parent = child_jobs[i].parent_process_id;
                break;
            }
        }
        frame->rax = parent;
        return false;
    }

    /* Each process is its own process group and session (there is no
       job control): getpgrp, getpgid and getsid report the process,
       setpgid and setsid are accepted and change nothing. */
    if (number == 111 || number == 112) {
        frame->rax = process->id;
        return false;
    }
    if (number == 121 || number == 124) {
        frame->rax = frame->rdi == 0 ? process->id : frame->rdi;
        return false;
    }
    if (number == 109) {
        frame->rax = 0;
        return false;
    }

    /* membarrier: OPOS runs every thread on one CPU, and a switch between
       threads is a full barrier, so the barrier commands have nothing to
       wait for. Supported: GLOBAL (1), PRIVATE_EXPEDITED (8) and its
       registration (16); command 0 lists them. musl uses it in dlopen. */
    if (number == 324) {
        const uint64_t supported = 1 | 8 | 16;
        if (frame->rsi != 0) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else if (frame->rdi == 0) {
            frame->rax = supported;
        } else if ((frame->rdi & supported) == frame->rdi
                   && (frame->rdi & (frame->rdi - 1)) == 0) {
            frame->rax = 0;
        } else {
            frame->rax = (uint64_t)(int64_t)-22;
        }
        return false;
    }

    if (number == 186) {
        struct user_thread *thread = user_current_thread(process);
        frame->rax = thread != NULL ? thread->id
                                    : (uint64_t)(int64_t)-3;
        return false;
    }

    /* getuid, getgid, geteuid, getegid */
    if (number == 102 || number == 104 || number == 107 || number == 108) {
        frame->rax = user_linux_uid(process);
        return false;
    }

    /* getresuid, getresgid: real, effective and saved are the same. */
    if (number == 118 || number == 120) {
        uintptr_t ids[3] = {(uintptr_t)frame->rdi, (uintptr_t)frame->rsi,
                            (uintptr_t)frame->rdx};
        frame->rax = 0;
        for (size_t i = 0; i < 3; i++) {
            if (!paging_user_range_valid(ids[i], sizeof(uint32_t), true,
                                         false)) {
                frame->rax = (uint64_t)(int64_t)-14;
                return false;
            }
        }
        for (size_t i = 0; i < 3; i++) {
            *(uint32_t *)ids[i] = user_linux_uid(process);
        }
        return false;
    }

    /* setuid, setgid, setreuid, setregid, setresuid, setresgid, setfsuid,
       setfsgid: only to the ids the process already has (-1 keeps one). */
    if (number == 105 || number == 106 || number == 113 || number == 114
        || number == 117 || number == 119 || number == 122
        || number == 123) {
        uint32_t uid = user_linux_uid(process);
        uint64_t values[3] = {frame->rdi, frame->rsi, frame->rdx};
        size_t count = number == 105 || number == 106 || number == 122
            || number == 123 ? 1 : number == 113 || number == 114 ? 2 : 3;
        bool allowed = true;
        for (size_t i = 0; i < count; i++) {
            uint32_t value = (uint32_t)values[i];
            if (value != uid && value != UINT32_MAX) {
                allowed = false;
            }
        }
        /* setfsuid and setfsgid return the previous id. */
        frame->rax = number == 122 || number == 123 ? uid
                   : allowed ? 0 : (uint64_t)(int64_t)-1;
        return false;
    }

    if (number == 63) {
        if (!paging_user_range_valid((uintptr_t)frame->rdi,
                                     sizeof(struct linux_utsname), true, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
        } else {
            struct linux_utsname *name =
                (struct linux_utsname *)(uintptr_t)frame->rdi;
            copy_utsname_field(name->sysname, "Linux");
            copy_utsname_field(name->nodename, "opos");
            copy_utsname_field(name->release, update_current_version());
            copy_utsname_field(name->version, "#1 OPOS");
            copy_utsname_field(name->machine, "x86_64");
            copy_utsname_field(name->domainname, "localdomain");
            frame->rax = 0;
        }
        return false;
    }

    if (number == 96) {
        if ((frame->rdi != 0
             && !paging_user_range_valid((uintptr_t)frame->rdi,
                                         sizeof(struct linux_timeval), true, false))
            || (frame->rsi != 0
                && !paging_user_range_valid((uintptr_t)frame->rsi,
                                            sizeof(struct linux_timezone),
                                            true, false))) {
            frame->rax = (uint64_t)(int64_t)-14;
        } else {
            if (frame->rdi != 0) {
                struct linux_timeval *time =
                    (struct linux_timeval *)(uintptr_t)frame->rdi;
                uint64_t seconds;
                uint64_t nanoseconds;
                user_wall_time(&seconds, &nanoseconds);
                time->seconds = (int64_t)seconds;
                time->microseconds = (int64_t)(nanoseconds / 1000);
            }
            if (frame->rsi != 0) {
                struct linux_timezone *timezone =
                    (struct linux_timezone *)(uintptr_t)frame->rsi;
                timezone->minutes_west = 0;
                timezone->dst_time = 0;
            }
            frame->rax = 0;
        }
        return false;
    }

    if (number == 35) {
        if (!paging_user_range_valid((uintptr_t)frame->rdi,
                                     sizeof(struct linux_timespec), false, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
            return false;
        }

        const struct linux_timespec *request =
            (const struct linux_timespec *)(uintptr_t)frame->rdi;
        if (request->seconds < 0 || request->nanoseconds < 0
            || request->nanoseconds >= 1000000000) {
            frame->rax = (uint64_t)(int64_t)-22;
            return false;
        }

        /* A tick at a time, so a signal (Ctrl+C) ends the sleep with
           EINTR and the time left, as on Linux. */
        uintptr_t remaining_address = (uintptr_t)frame->rsi;
        if (remaining_address != 0
            && !paging_user_range_valid(remaining_address,
                                        sizeof(struct linux_timespec), true,
                                        false)) {
            frame->rax = (uint64_t)(int64_t)-14;
            return false;
        }
        /* Real PIT ticks, so CLOCK_MONOTONIC shows at least the
           requested time passed. */
        uint64_t sleep_ticks;
        if (!timer_duration_ticks((uint64_t)request->seconds,
                                  (uint64_t)request->nanoseconds,
                                  &sleep_ticks)
            || sleep_ticks > UINT64_MAX / 2) {
            sleep_ticks = UINT64_MAX / 2;
        }
        uint64_t deadline = timer_ticks() + sleep_ticks;
        frame->rax = 0;
        for (;;) {
            uint64_t now = timer_ticks();
            if (now >= deadline) {
                break;
            }
            if (user_current_signal_pending()) {
                if (remaining_address != 0) {
                    uint64_t left_seconds;
                    uint64_t left_nanoseconds;
                    timer_ticks_duration(deadline - now, &left_seconds,
                                         &left_nanoseconds);
                    struct linux_timespec *remaining =
                        (struct linux_timespec *)remaining_address;
                    remaining->seconds = (int64_t)left_seconds;
                    remaining->nanoseconds = (int64_t)left_nanoseconds;
                }
                frame->rax = (uint64_t)(int64_t)-4;
                break;
            }
            /* An interrupted task (being ended) returns at once. */
            if (!scheduler_sleep_until(now + 1) || timer_ticks() <= now) {
                break;
            }
        }
        return false;
    }

    if (number == 318) {
        frame->rax = (uint64_t)user_linux_getrandom((uintptr_t)frame->rdi,
                                                    (size_t)frame->rsi);
        return false;
    }

    /* CLOCK_PROCESS_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID and the other
       monotonic clocks read as CLOCK_MONOTONIC: OPOS does not count CPU
       time per process yet. */
    if ((number == 228 || number == 229)
        && (frame->rdi == 2 || frame->rdi == 3 || frame->rdi == 4
            || frame->rdi == 7)) {
        frame->rdi = LINUX_CLOCK_MONOTONIC;
    }
    if (number == 228) {
        if (frame->rdi != LINUX_CLOCK_MONOTONIC
            && frame->rdi != LINUX_CLOCK_REALTIME) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else if (!paging_user_range_valid((uintptr_t)frame->rsi,
                                            sizeof(struct linux_timespec),
                                            true, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
        } else {
            struct linux_timespec *time =
                (struct linux_timespec *)(uintptr_t)frame->rsi;
            uint64_t seconds;
            uint64_t nanoseconds;
            if (frame->rdi == LINUX_CLOCK_REALTIME) {
                user_wall_time(&seconds, &nanoseconds);
            } else {
                timer_monotonic_time(&seconds, &nanoseconds);
            }
            time->seconds = (int64_t)seconds;
            time->nanoseconds = (int64_t)nanoseconds;
            frame->rax = 0;
        }
        return false;
    }

    if (number == 229) {
        if (frame->rdi != LINUX_CLOCK_MONOTONIC
            && frame->rdi != LINUX_CLOCK_REALTIME) {
            frame->rax = (uint64_t)(int64_t)-22;
        } else if (frame->rsi != 0
                   && !paging_user_range_valid((uintptr_t)frame->rsi,
                                               sizeof(struct linux_timespec),
                                               true, false)) {
            frame->rax = (uint64_t)(int64_t)-14;
        } else {
            if (frame->rsi != 0) {
                struct linux_timespec *resolution =
                    (struct linux_timespec *)(uintptr_t)frame->rsi;
                resolution->seconds = 0;
                resolution->nanoseconds =
                    (int64_t)timer_monotonic_resolution_nanoseconds();
            }
            frame->rax = 0;
        }
        return false;
    }

    /* prctl: PR_SET_NAME is accepted (the Task Manager keeps the file
       name), PR_GET_NAME gives that name; other options are EINVAL. */
    if (number == 157) {
        if (frame->rdi == 15) {
            frame->rax = 0;
        } else if (frame->rdi == 16) {
            if (!paging_user_range_valid((uintptr_t)frame->rsi, 16, true,
                                         false)) {
                frame->rax = (uint64_t)(int64_t)-14;
            } else {
                char *out = (char *)(uintptr_t)frame->rsi;
                size_t i = 0;
                for (; i < 15 && process->name[i] != '\0'; i++) {
                    out[i] = process->name[i];
                }
                out[i] = '\0';
                frame->rax = 0;
            }
        } else {
            frame->rax = (uint64_t)(int64_t)-22;
        }
        return false;
    }

    if (number == 158) {
        if (frame->rdi == LINUX_ARCH_SET_FS) {
            if (frame->rsi != 0
                && !paging_user_range_valid((uintptr_t)frame->rsi, 1, false, false)) {
                frame->rax = (uint64_t)(int64_t)-14;
                return false;
            }
            frame->fs_base = frame->rsi;
            frame->rax = 0;
        } else if (frame->rdi == LINUX_ARCH_GET_FS) {
            if (!paging_user_range_valid((uintptr_t)frame->rsi,
                                         sizeof(frame->fs_base), true, false)) {
                frame->rax = (uint64_t)(int64_t)-14;
                return false;
            }
            *(uint64_t *)(uintptr_t)frame->rsi = frame->fs_base;
            frame->rax = 0;
        } else if (frame->rdi == LINUX_ARCH_SET_GS) {
            /* Wine keeps each thread's TEB there. */
            if (frame->rsi >= USER_ADDRESS_LIMIT) {
                frame->rax = (uint64_t)(int64_t)-1; /* EPERM, as Linux */
                return false;
            }
            scheduler_set_user_gs_base(frame->rsi);
            frame->rax = 0;
        } else if (frame->rdi == LINUX_ARCH_GET_GS) {
            if (!paging_user_range_valid((uintptr_t)frame->rsi,
                                         sizeof(uint64_t), true, false)) {
                frame->rax = (uint64_t)(int64_t)-14;
                return false;
            }
            *(uint64_t *)(uintptr_t)frame->rsi = scheduler_user_gs_base();
            frame->rax = 0;
        } else {
            frame->rax = (uint64_t)(int64_t)-22;
        }
        return false;
    }

    if (number == 12) {
        if (!process->elf_image) {
            frame->rax = (uint64_t)(int64_t)-38;
            return false;
        }

        uintptr_t requested_break = (uintptr_t)frame->rdi;
        /* The heap's largest range is kept out of the mmap area
           (user_mmap_blocked). */
        uintptr_t maximum_break = process->heap_base
            + USER_HEAP_MAX_PAGES * PAGE_SIZE;
        if (requested_break == 0) {
            frame->rax = process->current_break;
            return false;
        }
        if (requested_break < process->initial_break
            || requested_break > maximum_break) {
            frame->rax = process->current_break;
            return false;
        }

        size_t requested_pages = requested_break <= process->heap_base ? 0
            : (requested_break - process->heap_base - 1) / PAGE_SIZE + 1;
        if (requested_pages > process->heap_page_count) {
            size_t original_page_count = process->heap_page_count;
            while (process->heap_page_count < requested_pages) {
                size_t page_index = process->heap_page_count;
                uint64_t physical_page = physical_page_alloc();
                if (physical_page == 0) {
                    break;
                }

                uint8_t *page = physical_page_to_hhdm(physical_page);
                if (page == NULL) {
                    physical_page_free(physical_page);
                    break;
                }
                for (size_t i = 0; i < PAGE_SIZE; i++) {
                    page[i] = 0;
                }

                uintptr_t address = process->heap_base + page_index * PAGE_SIZE;
                if (!paging_map_page(address, physical_page,
                                     PAGING_USER | PAGING_WRITABLE
                                         | PAGING_NO_EXECUTE)) {
                    physical_page_free(physical_page);
                    break;
                }
                process->heap_pages[page_index] = physical_page;
                process->heap_page_count++;
            }

            if (process->heap_page_count != requested_pages) {
                while (process->heap_page_count > original_page_count) {
                    size_t page_index = process->heap_page_count - 1;
                    uintptr_t address = process->heap_base + page_index * PAGE_SIZE;
                    if (!paging_unmap_page(address, NULL)
                        || !physical_page_free(process->heap_pages[page_index])) {
                        frame->rax = process->current_break;
                        return false;
                    }
                    process->heap_pages[page_index] = 0;
                    process->heap_page_count--;
                }
                frame->rax = process->current_break;
                return false;
            }
        } else {
            while (process->heap_page_count > requested_pages) {
                size_t page_index = process->heap_page_count - 1;
                uintptr_t address = process->heap_base + page_index * PAGE_SIZE;
                if (!paging_unmap_page(address, NULL)
                    || !physical_page_free(process->heap_pages[page_index])) {
                    frame->rax = process->current_break;
                    return false;
                }
                process->heap_pages[page_index] = 0;
                process->heap_page_count--;
            }
        }

        process->current_break = requested_break;
        frame->rax = process->current_break;
        return false;
    }

    if (number == 9) {
        if (!process->elf_image) {
            frame->rax = (uint64_t)(int64_t)-38;
            return false;
        }
        bool anonymous = (frame->r10 & USER_MMAP_ANONYMOUS) != 0;
        if ((frame->rdx & ~(uint64_t)(USER_PROT_READ | USER_PROT_WRITE
                                     | USER_PROT_EXEC)) != 0
            || (frame->rdx & (USER_PROT_WRITE | USER_PROT_EXEC))
                == (USER_PROT_WRITE | USER_PROT_EXEC)
            || (frame->r10 & ~(uint64_t)(USER_MMAP_PRIVATE
                                         | USER_MMAP_SHARED
                                         | USER_MMAP_ANONYMOUS
                                         | USER_MMAP_FIXED
                                         | USER_MMAP_FIXED_NOREPLACE
                                         | USER_MMAP_NO_EFFECT)) != 0
            || ((frame->r10 & 3) != USER_MMAP_PRIVATE
                && (frame->r10 & 3) != USER_MMAP_SHARED)
            /* As on Linux, an anonymous mapping ignores fd and offset:
               Wine's preloader passes fd -1 as a 32-bit int. */
            || (anonymous && (frame->rdx & USER_PROT_EXEC) != 0)
            || (!anonymous && (frame->r9 & (PAGE_SIZE - 1)) != 0)) {
            frame->rax = (uint64_t)(int64_t)-22;
            return false;
        }
        if (frame->rsi == 0
            || frame->rsi > USER_MMAP_MAX_PAGES * PAGE_SIZE) {
            frame->rax = (uint64_t)(int64_t)-12;
            return false;
        }

        struct user_file_descriptor *mapped_file = NULL;
        struct vfs_metadata mapped_metadata = {0};
        if (!anonymous) {
            mapped_file = user_file_descriptor(process, frame->r8);
            if (mapped_file == NULL) {
                frame->rax = (uint64_t)(int64_t)-9;
                return false;
            }
            if (mapped_file->kind != USER_OPEN_FILE_VFS
                || mapped_file->directory) {
                frame->rax = (uint64_t)(int64_t)-19;
                return false;
            }
            if (!mapped_file->readable
                || ((frame->r10 & 3) == USER_MMAP_SHARED
                    && (frame->rdx & USER_PROT_WRITE) != 0
                    && !mapped_file->writable)) {
                frame->rax = (uint64_t)(int64_t)-13;
                return false;
            }
            if (frame->r9 > SIZE_MAX
                || !vfs_object_metadata(mapped_file->object,
                                        &mapped_metadata)) {
                frame->rax = (uint64_t)(int64_t)-5;
                return false;
            }
        }

        size_t page_count = (size_t)(frame->rsi / PAGE_SIZE
            + (frame->rsi % PAGE_SIZE != 0));
        size_t first_page = USER_MMAP_MAX_PAGES;
        /* An address is a hint, or with MAP_FIXED the place to map
           (replacing what is there; MAP_FIXED_NOREPLACE fails with
           EEXIST instead). Only addresses in the mmap area work. */
        bool fixed = (frame->r10 & (USER_MMAP_FIXED
                                    | USER_MMAP_FIXED_NOREPLACE)) != 0;
        bool replace = false;
        uintptr_t wanted = (uintptr_t)frame->rdi;
        if (fixed || wanted != 0) {
            const uintptr_t area_end = USER_MMAP_BASE
                + USER_MMAP_MAX_PAGES * PAGE_SIZE;
            bool usable = (wanted & (PAGE_SIZE - 1)) == 0
                && wanted >= USER_MMAP_BASE && wanted < area_end
                && page_count <= (area_end - wanted) / PAGE_SIZE;
            if (fixed && !usable) {
                frame->rax = (uint64_t)(int64_t)(
                    (wanted & (PAGE_SIZE - 1)) != 0 ? -22 : -12);
                return false;
            }
            if (usable) {
                size_t at = (wanted - USER_MMAP_BASE) / PAGE_SIZE;
                /* The image, heap and stack are not replaced. */
                if (user_mmap_range_blocked(process, at, page_count)) {
                    if (fixed) {
                        frame->rax = (uint64_t)(int64_t)(
                            (frame->r10 & USER_MMAP_FIXED_NOREPLACE) != 0
                                ? -17 : -12);
                        return false;
                    }
                    usable = false;
                }
            }
            if (usable) {
                size_t at = (wanted - USER_MMAP_BASE) / PAGE_SIZE;
                bool taken = false;
                for (size_t i = at; !taken && i < at + page_count; i++) {
                    taken = user_mmap_used(process, i);
                }
                if (taken && (frame->r10 & USER_MMAP_FIXED_NOREPLACE) != 0) {
                    frame->rax = (uint64_t)(int64_t)-17;
                    return false;
                }
                if (!taken || fixed) {
                    first_page = at;
                    replace = taken;
                }
            }
        }
        if (first_page == USER_MMAP_MAX_PAGES) {
            first_page = user_mmap_find_free(process, page_count);
            if (first_page == USER_MMAP_MAX_PAGES) {
                frame->rax = (uint64_t)(int64_t)-12;
                return false;
            }
        }
        if (replace && !release_mmap_pages(process, first_page, page_count)) {
            frame->rax = (uint64_t)(int64_t)-12;
            return false;
        }
        if (!user_mmap_prepare(process, first_page, page_count)) {
            user_mmap_trim(process, first_page, page_count);
            frame->rax = (uint64_t)(int64_t)-12;
            return false;
        }

        uint64_t mapping_flags = USER_MMAP_RESERVED;
        if ((frame->rdx & USER_PROT_WRITE) != 0) {
            mapping_flags = PAGING_USER;
            mapping_flags |= PAGING_WRITABLE | PAGING_NO_EXECUTE;
        } else if ((frame->rdx & USER_PROT_EXEC) != 0) {
            mapping_flags = PAGING_USER;
        } else if ((frame->rdx & USER_PROT_READ) != 0) {
            mapping_flags = PAGING_USER | PAGING_NO_EXECUTE;
        }
        size_t mapped_pages = 0;
        if ((frame->r10 & 3) == USER_MMAP_SHARED) {
            size_t share = user_share_for(mapped_file);
            uint64_t file_page = anonymous ? 0 : frame->r9 / PAGE_SIZE;
            for (; share != USER_SHARES && mapped_pages < page_count;
                 mapped_pages++) {
                size_t entry;
                uint64_t physical_page = user_shared_get(
                    (uint8_t)share, file_page + mapped_pages,
                    (frame->rdx & USER_PROT_WRITE) != 0, &entry);
                if (physical_page == 0) {
                    break;
                }
                uintptr_t virtual_address = USER_MMAP_BASE
                    + (first_page + mapped_pages) * PAGE_SIZE;
                if (mapping_flags != USER_MMAP_RESERVED
                    && !paging_map_page(virtual_address, physical_page,
                                        mapping_flags)) {
                    (void)user_shared_put(entry);
                    break;
                }
                user_mmap_set(process, first_page + mapped_pages,
                              physical_page,
                              mapping_flags | USER_MMAP_SHARED_PAGE
                                  | ((uint64_t)entry << 32));
            }
            if (share != USER_SHARES) {
                user_share_drop_if_empty((uint8_t)share);
            }
            if (mapped_pages != page_count) {
                bool rolled_back = release_mmap_pages(process, first_page,
                                                      mapped_pages);
                user_mmap_trim(process, first_page, page_count);
                frame->rax = rolled_back ? (uint64_t)(int64_t)-12
                                         : (uint64_t)(int64_t)-5;
                return false;
            }
            frame->rax = USER_MMAP_BASE + first_page * PAGE_SIZE;
            return false;
        }
        if ((frame->r10 & 3) != USER_MMAP_SHARED && mapped_file != NULL
            && mapped_file->share != 0) {
            /* MAP_PRIVATE of a file that is MAP_SHARED elsewhere: its
               shared pages, copied on the first write. */
            size_t share = mapped_file->share - 1u;
            uint64_t file_page = frame->r9 / PAGE_SIZE;
            for (; mapped_pages < page_count; mapped_pages++) {
                size_t entry;
                uint64_t physical_page = user_shared_get(
                    (uint8_t)share, file_page + mapped_pages, false, &entry);
                if (physical_page == 0) {
                    break;
                }
                uint64_t raw = mapping_flags | USER_MMAP_SHARED_PAGE
                    | USER_MMAP_COPY_ON_WRITE | ((uint64_t)entry << 32);
                if (mapping_flags != USER_MMAP_RESERVED
                    && !paging_map_page(USER_MMAP_BASE
                                            + (first_page + mapped_pages)
                                                * PAGE_SIZE,
                                        physical_page,
                                        user_mmap_paging_flags(raw))) {
                    (void)user_shared_put(entry);
                    break;
                }
                user_mmap_set(process, first_page + mapped_pages,
                              physical_page, raw);
            }
            if (mapped_pages != page_count) {
                bool rolled_back = release_mmap_pages(process, first_page,
                                                      mapped_pages);
                user_mmap_trim(process, first_page, page_count);
                frame->rax = rolled_back ? (uint64_t)(int64_t)-12
                                         : (uint64_t)(int64_t)-5;
                return false;
            }
            frame->rax = USER_MMAP_BASE + first_page * PAGE_SIZE;
            return false;
        }
        if (mapping_flags == USER_MMAP_RESERVED && mapped_file == NULL) {
            /* Anonymous PROT_NONE: reserved without memory, so large
               reservations (Wine's, MAP_NORESERVE) cost only entries. */
            for (; mapped_pages < page_count; mapped_pages++) {
                user_mmap_set(process, first_page + mapped_pages, 0,
                              USER_MMAP_RESERVED);
            }
        }
        for (; mapped_pages < page_count; mapped_pages++) {
            uint64_t physical_page = physical_page_alloc();
            if (physical_page == 0) {
                break;
            }
            uint8_t *page = physical_page_to_hhdm(physical_page);
            if (page == NULL) {
                physical_page_free(physical_page);
                break;
            }
            for (size_t i = 0; i < PAGE_SIZE; i++) {
                page[i] = 0;
            }

            if (mapped_file != NULL) {
                size_t mapping_offset = mapped_pages * PAGE_SIZE;
                size_t file_offset = (size_t)frame->r9 + mapping_offset;
                size_t bytes_to_read = 0;
                if (file_offset >= (size_t)frame->r9
                    && file_offset < mapped_metadata.size
                    && mapping_offset < frame->rsi) {
                    bytes_to_read = mapped_metadata.size - file_offset;
                    if (bytes_to_read > PAGE_SIZE) {
                        bytes_to_read = PAGE_SIZE;
                    }
                    size_t mapping_remaining = (size_t)frame->rsi
                        - mapping_offset;
                    if (bytes_to_read > mapping_remaining) {
                        bytes_to_read = mapping_remaining;
                    }
                }
                size_t bytes_read = 0;
                if (bytes_to_read != 0
                    && (!vfs_object_read_at(mapped_file->object, file_offset,
                                            page, bytes_to_read, &bytes_read)
                        || bytes_read != bytes_to_read)) {
                    physical_page_free(physical_page);
                    break;
                }
            }

            uintptr_t virtual_address =
                USER_MMAP_BASE + (first_page + mapped_pages) * PAGE_SIZE;
            if (mapping_flags != USER_MMAP_RESERVED
                && !paging_map_page(virtual_address, physical_page,
                                    mapping_flags)) {
                physical_page_free(physical_page);
                break;
            }
            user_mmap_set(process, first_page + mapped_pages, physical_page,
                          mapping_flags);
        }
        if (mapped_pages != page_count) {
            bool rolled_back = release_mmap_pages(process, first_page,
                                                  mapped_pages);
            user_mmap_trim(process, first_page, page_count);
            frame->rax = rolled_back ? (uint64_t)(int64_t)-12
                                     : (uint64_t)(int64_t)-5;
            return false;
        }

        frame->rax = USER_MMAP_BASE + first_page * PAGE_SIZE;
        return false;
    }

    /*
     * mremap: shrink in place, grow in place when the pages after the
     * mapping are free, else (MREMAP_MAYMOVE) move the pages to a free
     * run without copying them. MREMAP_FIXED is not supported.
     */
    if (number == 25) {
        if (!process->elf_image) {
            frame->rax = (uint64_t)(int64_t)-38;
            return false;
        }
        uintptr_t old_address = (uintptr_t)frame->rdi;
        uint64_t old_size = frame->rsi;
        uint64_t new_size = frame->rdx;
        uint64_t flags = frame->r10;
        const uint64_t area_end = USER_MMAP_BASE
            + USER_MMAP_MAX_PAGES * PAGE_SIZE;
        if ((flags & ~(uint64_t)1) != 0 || (old_address & (PAGE_SIZE - 1)) != 0
            || old_size == 0 || new_size == 0
            || old_address < USER_MMAP_BASE || old_address >= area_end
            || old_size > area_end - old_address) {
            frame->rax = (uint64_t)(int64_t)-22;
            return false;
        }
        if (new_size > USER_MMAP_MAX_PAGES * PAGE_SIZE) {
            frame->rax = (uint64_t)(int64_t)-12;
            return false;
        }
        size_t first = (old_address - USER_MMAP_BASE) / PAGE_SIZE;
        size_t old_pages = (size_t)((old_size + PAGE_SIZE - 1) / PAGE_SIZE);
        size_t new_pages = (size_t)((new_size + PAGE_SIZE - 1) / PAGE_SIZE);
        for (size_t i = first; i < first + old_pages; i++) {
            if (!user_mmap_used(process, i)) {
                frame->rax = (uint64_t)(int64_t)-14;
                return false;
            }
        }
        if (new_pages <= old_pages) {
            frame->rax = release_mmap_pages(process, first + new_pages,
                                            old_pages - new_pages)
                ? old_address : (uint64_t)(int64_t)-5;
            return false;
        }
        uint64_t mapping_flags = user_mmap_flags(process, first + old_pages - 1);
        bool in_place = first + new_pages <= USER_MMAP_MAX_PAGES
            && !user_mmap_range_blocked(process, first + old_pages,
                                        new_pages - old_pages);
        for (size_t i = first + old_pages; in_place && i < first + new_pages;
             i++) {
            in_place = !user_mmap_used(process, i);
        }
        size_t target = first;
        if (!in_place) {
            if ((flags & 1) == 0) {
                frame->rax = (uint64_t)(int64_t)-12;
                return false;
            }
            target = user_mmap_find_free(process, new_pages);
            if (target == USER_MMAP_MAX_PAGES) {
                frame->rax = (uint64_t)(int64_t)-12;
                return false;
            }
        }
        if (!user_mmap_prepare(process, target, new_pages)) {
            user_mmap_trim(process, target, new_pages);
            frame->rax = (uint64_t)(int64_t)-12;
            return false;
        }
        /* New zeroed pages after the moved or kept ones, first, so a
           failure leaves the old mapping as it was. */
        size_t added = 0;
        for (size_t i = target + old_pages; i < target + new_pages; i++) {
            uint64_t physical_page = physical_page_alloc();
            uint8_t *page = physical_page == 0 ? NULL
                : physical_page_to_hhdm(physical_page);
            if (page == NULL) {
                if (physical_page != 0) {
                    physical_page_free(physical_page);
                }
                break;
            }
            for (size_t j = 0; j < PAGE_SIZE; j++) {
                page[j] = 0;
            }
            if (mapping_flags != USER_MMAP_RESERVED
                && !paging_map_page(USER_MMAP_BASE + i * PAGE_SIZE,
                                    physical_page, mapping_flags)) {
                physical_page_free(physical_page);
                break;
            }
            user_mmap_set(process, i, physical_page, mapping_flags);
            added++;
        }
        if (added != new_pages - old_pages) {
            (void)release_mmap_pages(process, target + old_pages, added);
            user_mmap_trim(process, target, new_pages);
            frame->rax = (uint64_t)(int64_t)-12;
            return false;
        }
        for (size_t i = 0; target != first && i < old_pages; i++) {
            uint64_t physical_page = user_mmap_page(process, first + i);
            uint64_t page_flags = user_mmap_paging_flags(
                user_mmap_raw_flags(process, first + i));
            if (page_flags != USER_MMAP_RESERVED
                && (!paging_unmap_page(USER_MMAP_BASE + (first + i) * PAGE_SIZE,
                                       NULL)
                    || !paging_map_page(
                           USER_MMAP_BASE + (target + i) * PAGE_SIZE,
                           physical_page, page_flags))) {
                frame->rax = (uint64_t)(int64_t)-5;
                return false;
            }
            user_mmap_set(process, target + i, physical_page,
                          user_mmap_raw_flags(process, first + i));
            user_mmap_set(process, first + i, 0, 0);
        }
        if (target != first) {
            user_mmap_trim(process, first, old_pages);
        }
        frame->rax = USER_MMAP_BASE + target * PAGE_SIZE;
        return false;
    }

    /*
     * getrlimit and prlimit64 (this process only). RLIMIT_NOFILE and
     * RLIMIT_STACK report OPOS's limits; the rest are unlimited. Lowering
     * a limit is accepted and not enforced.
     */
    if (number == 97 || number == 302) {
        uint64_t resource = number == 97 ? frame->rdi : frame->rsi;
        uintptr_t old_limit = number == 97 ? (uintptr_t)frame->rsi
                                           : (uintptr_t)frame->r10;
        if (number == 302 && frame->rdi != 0
            && frame->rdi != process->id) {
            frame->rax = (uint64_t)(int64_t)-3;
            return false;
        }
        if (resource >= 16) {
            frame->rax = (uint64_t)(int64_t)-22;
            return false;
        }
        uint64_t value = resource == 7 ? USER_DESCRIPTOR_CAPACITY
                       : resource == 3 ? (uint64_t)USER_STACK_PAGES * PAGE_SIZE
                       : UINT64_MAX;
        if (old_limit != 0) {
            if (!paging_user_range_valid(old_limit, 2 * sizeof(uint64_t),
                                         true, false)) {
                frame->rax = (uint64_t)(int64_t)-14;
                return false;
            }
            ((uint64_t *)old_limit)[0] = value;
            ((uint64_t *)old_limit)[1] = value;
        }
        if (number == 302 && frame->rdx != 0) {
            if (!paging_user_range_valid((uintptr_t)frame->rdx,
                                         2 * sizeof(uint64_t), false, false)) {
                frame->rax = (uint64_t)(int64_t)-14;
                return false;
            }
            const uint64_t *requested = (const uint64_t *)(uintptr_t)frame->rdx;
            if (requested[0] > requested[1] || requested[1] > value) {
                frame->rax = (uint64_t)(int64_t)-1;
                return false;
            }
        }
        frame->rax = 0;
        return false;
    }

    if (number == 11) {
        if (!process->elf_image) {
            frame->rax = (uint64_t)(int64_t)-38;
            return false;
        }
        if (frame->rdi < USER_MMAP_BASE
            || frame->rdi >= USER_MMAP_BASE + USER_MMAP_MAX_PAGES * PAGE_SIZE
            || (frame->rdi & (PAGE_SIZE - 1)) != 0 || frame->rsi == 0
            || frame->rsi > USER_MMAP_MAX_PAGES * PAGE_SIZE) {
            frame->rax = (uint64_t)(int64_t)-22;
            return false;
        }

        size_t first_page = (frame->rdi - USER_MMAP_BASE) / PAGE_SIZE;
        size_t page_count = (size_t)(frame->rsi / PAGE_SIZE
            + (frame->rsi % PAGE_SIZE != 0));
        if (page_count > USER_MMAP_MAX_PAGES - first_page) {
            frame->rax = (uint64_t)(int64_t)-22;
            return false;
        }
        /* As on Linux, parts that are not mapped are skipped; the image,
           heap and stack are not mmap pages and stay. */
        frame->rax = release_mmap_pages(process, first_page, page_count)
            ? 0 : (uint64_t)(int64_t)-5;
        return false;
    }

    if (number == 10) {
        if (!process->elf_image) {
            frame->rax = (uint64_t)(int64_t)-38;
            return false;
        }
        if ((frame->rdi & (PAGE_SIZE - 1)) != 0 || frame->rsi == 0
            || frame->rsi > USER_MMAP_MAX_PAGES * PAGE_SIZE
            || (frame->rdx & ~(uint64_t)(USER_PROT_READ | USER_PROT_WRITE
                                         | USER_PROT_EXEC)) != 0
            || (frame->rdx & (USER_PROT_WRITE | USER_PROT_EXEC))
                == (USER_PROT_WRITE | USER_PROT_EXEC)
            ) {
            frame->rax = (uint64_t)(int64_t)-22;
            return false;
        }
        /* The image's segments lie in the mmap area's range but have no
           mmap pages. */
        if (frame->rdi < USER_MMAP_BASE
            || (frame->rdi < USER_ADDRESS_LIMIT
                && !user_mmap_used(process, user_mmap_index(frame->rdi)))) {
            frame->rax = (uint64_t)user_protect_image_pages(
                process, (uintptr_t)frame->rdi, frame->rsi, frame->rdx);
            return false;
        }
        if (frame->rdi >= USER_MMAP_BASE + USER_MMAP_MAX_PAGES * PAGE_SIZE
            || frame->rsi > UINTPTR_MAX - frame->rdi) {
            frame->rax = (uint64_t)(int64_t)-12;
            return false;
        }

        size_t page_count = (size_t)(frame->rsi / PAGE_SIZE
            + (frame->rsi % PAGE_SIZE != 0));
        size_t first_page = (frame->rdi - USER_MMAP_BASE) / PAGE_SIZE;
        if (page_count > USER_MMAP_MAX_PAGES - first_page
            || frame->rdi + frame->rsi
                > USER_MMAP_BASE + USER_MMAP_MAX_PAGES * PAGE_SIZE) {
            frame->rax = (uint64_t)(int64_t)-12;
            return false;
        }
        for (size_t i = first_page; i < first_page + page_count; i++) {
            if (!user_mmap_used(process, i)) {
                frame->rax = (uint64_t)(int64_t)-12;
                return false;
            }
        }

        uint64_t flags = USER_MMAP_RESERVED;
        if ((frame->rdx & USER_PROT_WRITE) != 0) {
            flags = PAGING_USER;
            flags |= PAGING_WRITABLE | PAGING_NO_EXECUTE;
        } else if ((frame->rdx & USER_PROT_EXEC) != 0) {
            flags = PAGING_USER;
        } else if ((frame->rdx & USER_PROT_READ) != 0) {
            flags = PAGING_USER | PAGING_NO_EXECUTE;
        }
        for (size_t i = first_page; i < first_page + page_count; i++) {
            uintptr_t address = USER_MMAP_BASE + i * PAGE_SIZE;
            bool changed;
            uint64_t page_flags = user_mmap_flags(process, i);
            uint64_t physical_page = user_mmap_page(process, i);
            uint64_t share_bits = user_mmap_raw_flags(process, i)
                & USER_MMAP_SHARE_BITS;
            uint64_t paging_flags = user_mmap_paging_flags(flags
                                                           | share_bits);
            if (physical_page == 0 && flags != USER_MMAP_RESERVED) {
                /* Reserved without memory: a zeroed page now. */
                physical_page = user_mmap_zeroed_page();
                if (physical_page == 0) {
                    frame->rax = (uint64_t)(int64_t)-12;
                    return false;
                }
            }
            if (flags == USER_MMAP_RESERVED) {
                changed = page_flags == USER_MMAP_RESERVED
                    || paging_unmap_page(address, NULL);
            } else if (page_flags == USER_MMAP_RESERVED) {
                changed = paging_map_page(address, physical_page,
                                          paging_flags);
            } else {
                changed = paging_protect_range(address, 1, paging_flags);
            }
            if (!changed) {
                frame->rax = (uint64_t)(int64_t)-12;
                return false;
            }
            if ((share_bits & USER_MMAP_SHARED_PAGE) != 0
                && (share_bits & USER_MMAP_COPY_ON_WRITE) == 0
                && (flags & PAGING_WRITABLE) != 0) {
                user_shared_pages[USER_MMAP_SHARE_ENTRY(share_bits)].written
                    = true;
            }
            user_mmap_set(process, i, physical_page, flags | share_bits);
        }
        frame->rax = 0;
        return false;
    }

    /* msync: shared pages go back to their file now. */
    if (number == 26) {
        uintptr_t address = (uintptr_t)frame->rdi;
        uint64_t length = frame->rsi;
        const uint64_t area_end = USER_MMAP_BASE
            + USER_MMAP_MAX_PAGES * PAGE_SIZE;
        if ((address & (PAGE_SIZE - 1)) != 0 || (frame->rdx & ~7ull) != 0) {
            frame->rax = (uint64_t)(int64_t)-22;
            return false;
        }
        if (address < USER_MMAP_BASE || address >= area_end
            || length > area_end - address) {
            frame->rax = (uint64_t)(int64_t)-12;
            return false;
        }
        size_t first = (address - USER_MMAP_BASE) / PAGE_SIZE;
        size_t count = (size_t)((length + PAGE_SIZE - 1) / PAGE_SIZE);
        for (size_t i = first; i < first + count; i++) {
            if (!user_mmap_used(process, i)) {
                frame->rax = (uint64_t)(int64_t)-12;
                return false;
            }
            uint64_t raw = user_mmap_raw_flags(process, i);
            if ((raw & USER_MMAP_SHARED_PAGE) != 0) {
                user_shared_write_back(
                    &user_shared_pages[USER_MMAP_SHARE_ENTRY(raw)]);
            }
        }
        frame->rax = 0;
        return false;
    }

    /* sched_yield */
    if (number == 24) {
        scheduler_yield_current();
        frame->rax = 0;
        return false;
    }

    /*
     * Scheduling policy and priority (getpriority, setpriority and the
     * sched_* calls). OPOS has one processor and one round-robin policy,
     * so every thread runs as SCHED_OTHER with nice 0 on CPU 0. Requests
     * that keep that are accepted; real-time policies and a lower nice
     * value are refused as for a normal Linux user.
     */
    if ((number >= 140 && number <= 148) || number == 203
        || number == 204) {
        frame->rax = (uint64_t)user_linux_scheduling(process, number,
                                                     frame);
        return false;
    }

    if (number == 60 || number == 231) {
        if (number == 231 && process->active_threads > 1) {
            /* The other threads end too, with the same status. */
            process->group_status = file_descriptor;
            process->group_exit = true;
            user_process_interrupt_threads(process);
        }
        frame->rax = file_descriptor;
        return true;
    }

    user_linux_unimplemented(process, number);
    frame->rax = (uint64_t)(int64_t)-38;
    return false;
}

/*
 * Last check before SYSRET. rt_sigreturn, signal delivery, execve and
 * arch_prctl can all put values from user memory into the saved frame:
 * - RFLAGS: SYSRET keeps IOPL, so IOPL 3 would give ring 3 port I/O
 *   (direct disk access). Only arithmetic flags, DF, AC and ID may pass.
 * - RIP: a non-canonical RIP makes Intel CPUs fault in ring 0 after the
 *   user stack is loaded. Linux stops one page below the user top too.
 * - FS base: WRMSR with a non-canonical value faults in ring 0.
 * A bad value ends the process (SIGSEGV) instead of crashing the kernel.
 */
#define USER_RFLAGS_ALLOWED 0x00240cd5ULL
#define USER_RFLAGS_FORCED 0x00000202ULL
#define USER_USER_CODE_SELECTOR 0x43
#define USER_USER_CODE32_SELECTOR 0x23
#define USER_USER_DATA_SELECTOR 0x3b

bool user_linux_return_check(void *saved_registers, bool exiting) {
    struct linux_syscall_frame *frame = saved_registers;
    if (exiting || frame == NULL) {
        return exiting;
    }
    frame->flags = (frame->flags & USER_RFLAGS_ALLOWED) | USER_RFLAGS_FORCED;
    const struct user_thread *thread =
        user_current_thread(scheduler_current_context());
    /* iretq to 32-bit code faults on an address above 4 GiB. */
    bool to_32bit = thread != NULL && thread->full_return
        && thread->full.cs == USER_USER_CODE32_SELECTOR;
    if (frame->instruction_pointer
            >= (to_32bit ? 1ULL << 32 : USER_ADDRESS_LIMIT)
        || frame->fs_base >= USER_ADDRESS_LIMIT
        || scheduler_linux_syscall_user_stack() >= USER_ADDRESS_LIMIT) {
        frame->rax = 128 + 11;
        return true;
    }
    return false;
}

/*
 * Linux signal frames (struct rt_sigframe): the restorer's address, a
 * ucontext_t with every register (uc_mcontext), the old mask and the
 * alternate stack, then siginfo_t, and the FPU state (fxsave) the
 * context points at. rt_sigreturn restores all of it, changes included
 * (Wine edits contexts to turn faults into Windows exceptions), and
 * returns through iretq, as sysret would lose rcx and r11.
 */
#define LINUX_UCONTEXT_FRAME_SIZE 304 /* to uc_sigmask (8 bytes) included */
#define LINUX_UC_STACK 16
#define LINUX_UC_GREGS 40
#define LINUX_UC_FPREGS 224
#define LINUX_UC_SIGMASK 296
#define LINUX_FPSTATE_SIZE 512
#define LINUX_SS_ONSTACK 1
#define LINUX_SS_DISABLE 2
#define LINUX_SS_AUTODISARM (1u << 31)
#define LINUX_MINSIGSTKSZ 2048

/* In gregs order (REG_R8 ... REG_EFL). */
struct user_register_set {
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, rflags;
    uint64_t cs; /* 32-bit code (Wine) or 64-bit; handlers are 64-bit */
};

/* What exception_common saves (struct exception_frame follows it). */
struct user_interrupt_registers {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rdi, rsi, rbp, rbx, rdx, rcx, rax;
};

static bool user_on_alt_stack(const struct user_thread *thread,
                              uintptr_t stack) {
    return thread->alt_stack_size != 0 && stack >= thread->alt_stack
        && stack - thread->alt_stack < thread->alt_stack_size;
}

/*
 * Builds the frame for signal_number on the thread's stack (or its
 * alternate one with SA_ONSTACK) from regs, and points regs at the
 * handler. false when the frame does not fit: the caller then ends the
 * process, as Linux does.
 */
static bool user_signal_setup(struct user_thread *thread,
                              uint64_t signal_number,
                              const struct linux_signal_action *action,
                              struct user_register_set *regs,
                              const uint8_t info[LINUX_SIGINFO_SIZE],
                              uint64_t trap, uint64_t error, uint64_t cr2,
                              uint64_t old_mask) {
    bool on_alt = user_on_alt_stack(thread, regs->rsp);
    uintptr_t top = regs->rsp - LINUX_SIGNAL_RED_ZONE_SIZE;
    if ((action->flags & LINUX_SA_ONSTACK) != 0
        && thread->alt_stack_size != 0 && !on_alt) {
        top = thread->alt_stack + thread->alt_stack_size;
    }
    const size_t below = sizeof(uint64_t) + LINUX_UCONTEXT_FRAME_SIZE
        + LINUX_SIGINFO_SIZE;
    if (top < LINUX_FPSTATE_SIZE + below + 128 || top > USER_ADDRESS_LIMIT) {
        return false;
    }
    uintptr_t fpstate = (top - LINUX_FPSTATE_SIZE) & ~(uintptr_t)63;
    /* At the handler's first instruction rsp + 8 is 16-aligned. */
    uintptr_t frame = ((fpstate - below) & ~(uintptr_t)15) - 8;
    if (!paging_user_range_valid(frame, top - frame, true, false)) {
        return false;
    }
    uintptr_t context = frame + sizeof(uint64_t);
    uintptr_t info_address = context + LINUX_UCONTEXT_FRAME_SIZE;

    static uint8_t fpu[SCHEDULER_FPU_STATE_SIZE] __attribute__((aligned(16)));
    scheduler_save_current_fpu(fpu);
    for (size_t i = 0; i < LINUX_FPSTATE_SIZE; i++) {
        ((uint8_t *)fpstate)[i] = fpu[i];
    }
    for (size_t i = 0; i < below; i++) {
        ((uint8_t *)frame)[i] = 0;
    }
    *(uint64_t *)frame = action->restorer;
    *(uint64_t *)(context + LINUX_UC_STACK) = thread->alt_stack;
    *(uint32_t *)(context + LINUX_UC_STACK + 8) =
        thread->alt_stack_size == 0 ? LINUX_SS_DISABLE
        : on_alt ? LINUX_SS_ONSTACK : 0;
    *(uint64_t *)(context + LINUX_UC_STACK + 16) = thread->alt_stack_size;
    uint64_t *gregs = (uint64_t *)(context + LINUX_UC_GREGS);
    const uint64_t *values = (const uint64_t *)regs;
    for (size_t i = 0; i < 18; i++) {
        gregs[i] = values[i];
    }
    gregs[18] = regs->cs
        | (uint64_t)USER_USER_DATA_SELECTOR << 48; /* cs, gs, fs, ss */
    gregs[19] = error;
    gregs[20] = trap;
    gregs[21] = old_mask;
    gregs[22] = cr2;
    *(uint64_t *)(context + LINUX_UC_FPREGS) = fpstate;
    *(uint64_t *)(context + LINUX_UC_SIGMASK) = old_mask;
    for (size_t i = 0; i < LINUX_SIGINFO_SIZE; i++) {
        ((uint8_t *)info_address)[i] = info[i];
    }

    regs->rsp = frame;
    regs->rip = action->handler;
    regs->rdi = signal_number;
    regs->rsi = info_address;
    regs->rdx = context;
    regs->rax = 0;
    regs->rflags &= ~(uint64_t)0x10500; /* TF, DF, RF */
    regs->cs = USER_USER_CODE_SELECTOR;
    return true;
}

/* The handler's mask, and SA_RESETHAND. */
static void user_signal_entered(struct user_process *process,
                                struct user_thread *thread,
                                uint64_t signal_index,
                                const struct linux_signal_action *action) {
    thread->signal_mask |= action->mask;
    if ((action->flags & LINUX_SA_NODEFER) == 0) {
        thread->signal_mask |= 1ULL << signal_index;
    }
    thread->signal_mask &= ~((1ULL << (LINUX_SIGKILL - 1))
                             | (1ULL << (LINUX_SIGSTOP - 1)));
    if ((action->flags & LINUX_SA_RESETHAND) != 0) {
        process->signal_actions[signal_index] =
            (struct linux_signal_action) {0};
    }
}

/* A syscall's registers: rcx and r11 hold rip and rflags after it. */
static void user_syscall_registers(const struct linux_syscall_frame *frame,
                                   struct user_register_set *regs) {
    *regs = (struct user_register_set) {
        .r8 = frame->r8, .r9 = frame->r9, .r10 = frame->r10,
        .r11 = frame->flags, .r12 = frame->r12, .r13 = frame->r13,
        .r14 = frame->r14, .r15 = frame->r15, .rdi = frame->rdi,
        .rsi = frame->rsi, .rbp = frame->rbp, .rbx = frame->rbx,
        .rdx = frame->rdx, .rax = frame->rax,
        .rcx = frame->instruction_pointer,
        .rsp = scheduler_linux_syscall_user_stack(),
        .rip = frame->instruction_pointer, .rflags = frame->flags,
        .cs = USER_USER_CODE_SELECTOR,
    };
}

/* Returns from the syscall into regs, all of them (through iretq). */
static void user_syscall_set_registers(struct user_thread *thread,
                                       struct linux_syscall_frame *frame,
                                       const struct user_register_set *regs) {
    frame->r8 = regs->r8;
    frame->r9 = regs->r9;
    frame->r10 = regs->r10;
    frame->r12 = regs->r12;
    frame->r13 = regs->r13;
    frame->r14 = regs->r14;
    frame->r15 = regs->r15;
    frame->rdi = regs->rdi;
    frame->rsi = regs->rsi;
    frame->rbp = regs->rbp;
    frame->rbx = regs->rbx;
    frame->rdx = regs->rdx;
    frame->rax = regs->rax;
    frame->instruction_pointer = regs->rip;
    frame->flags = regs->rflags;
    scheduler_linux_syscall_set_user_stack(regs->rsp);
    thread->full_return = true;
    thread->full = (struct user_full_return) {
        .cs = regs->cs,
        .rsp = regs->rsp,
        .rcx = regs->rcx,
        .r11 = regs->r11,
    };
}

/* Called on the way out of every syscall: the iretq frame when this one
   returns with all registers, else NULL (sysret). */
void *user_linux_full_return_block(void *saved_registers) {
    struct linux_syscall_frame *frame = saved_registers;
    struct user_thread *thread =
        user_current_thread(scheduler_current_context());
    if (thread == NULL || !thread->full_return) {
        return NULL;
    }
    thread->full_return = false;
    thread->full.rip = frame->instruction_pointer;
    thread->full.rflags = frame->flags;
    thread->full.rsp = scheduler_linux_syscall_user_stack();
    thread->full.ss = USER_USER_DATA_SELECTOR;
    return &thread->full;
}

/* rt_sigreturn: the context the handler left at rsp. */
static int64_t user_linux_signal_return(struct user_thread *thread,
                                        struct linux_syscall_frame *frame) {
    uintptr_t context = scheduler_linux_syscall_user_stack();
    if (!paging_user_range_valid(context, LINUX_UCONTEXT_FRAME_SIZE, false,
                                 false)) {
        return -14;
    }
    struct user_register_set regs;
    uint64_t *values = (uint64_t *)&regs;
    const uint64_t *gregs = (const uint64_t *)(context + LINUX_UC_GREGS);
    for (size_t i = 0; i < 18; i++) {
        values[i] = gregs[i];
    }
    if (regs.rip >= USER_ADDRESS_LIMIT || regs.rsp >= USER_ADDRESS_LIMIT) {
        return -14;
    }
    regs.rflags = (regs.rflags & USER_RFLAGS_ALLOWED) | USER_RFLAGS_FORCED;
    regs.cs = (gregs[18] & 0xffff) == USER_USER_CODE32_SELECTOR
        ? USER_USER_CODE32_SELECTOR : USER_USER_CODE_SELECTOR;
    uintptr_t fpstate = *(const uint64_t *)(context + LINUX_UC_FPREGS);
    if (fpstate != 0) {
        if (!paging_user_range_valid(fpstate, LINUX_FPSTATE_SIZE, false,
                                     false)) {
            return -14;
        }
        static uint8_t fpu[SCHEDULER_FPU_STATE_SIZE]
            __attribute__((aligned(16)));
        static uint8_t current[SCHEDULER_FPU_STATE_SIZE]
            __attribute__((aligned(16)));
        for (size_t i = 0; i < LINUX_FPSTATE_SIZE; i++) {
            fpu[i] = ((const uint8_t *)fpstate)[i];
        }
        /* fxrstor faults on reserved MXCSR bits: keep only valid ones. */
        scheduler_save_current_fpu(current);
        uint32_t mask = *(uint32_t *)(current + 28);
        *(uint32_t *)(fpu + 24) &= mask != 0 ? mask : 0xffbf;
        *(uint32_t *)(fpu + 28) = *(uint32_t *)(current + 28);
        scheduler_restore_current_fpu(fpu);
    }
    thread->signal_mask = *(const uint64_t *)(context + LINUX_UC_SIGMASK)
        & ~((1ULL << (LINUX_SIGKILL - 1)) | (1ULL << (LINUX_SIGSTOP - 1)));
    user_syscall_set_registers(thread, frame, &regs);
    return 0;
}

/* sigaltstack */
static int64_t user_linux_sigaltstack(struct user_thread *thread,
                                      uintptr_t new_address,
                                      uintptr_t old_address) {
    bool on_alt = user_on_alt_stack(thread,
                                    scheduler_linux_syscall_user_stack());
    if (old_address != 0) {
        if (!paging_user_range_valid(old_address, 24, true, false)) {
            return -14;
        }
        *(uint64_t *)old_address = thread->alt_stack;
        *(uint32_t *)(old_address + 8) = thread->alt_stack_size == 0
            ? LINUX_SS_DISABLE : on_alt ? LINUX_SS_ONSTACK : 0;
        *(uint32_t *)(old_address + 12) = 0;
        *(uint64_t *)(old_address + 16) = thread->alt_stack_size;
    }
    if (new_address == 0) {
        return 0;
    }
    if (!paging_user_range_valid(new_address, 24, false, false)) {
        return -14;
    }
    uintptr_t stack = *(const uint64_t *)new_address;
    uint32_t flags = *(const uint32_t *)(new_address + 8);
    uint64_t size = *(const uint64_t *)(new_address + 16);
    if (on_alt) {
        return -1; /* EPERM */
    }
    if ((flags & LINUX_SS_DISABLE) != 0) {
        thread->alt_stack = 0;
        thread->alt_stack_size = 0;
        return 0;
    }
    if ((flags & ~LINUX_SS_AUTODISARM) != 0) {
        return -22;
    }
    if (size < LINUX_MINSIGSTKSZ) {
        return -12;
    }
    if (stack >= USER_ADDRESS_LIMIT || size > USER_ADDRESS_LIMIT - stack) {
        return -14;
    }
    thread->alt_stack = stack;
    thread->alt_stack_size = (size_t)size;
    return 0;
}

/*
 * A CPU exception in a Linux program: the signal Linux sends for it,
 * delivered to the program's handler. false when there is none (no
 * handler, or the signal is blocked): the program ends, as before.
 */
bool user_exception_signal(uint64_t vector, uint64_t error,
                           void *saved_frame, void *saved_registers) {
    struct exception_frame *frame = saved_frame;
    struct user_interrupt_registers *saved = saved_registers;
    struct user_process *process = scheduler_current_context();
    struct user_thread *thread = user_current_thread(process);
    if (process == NULL || thread == NULL || frame == NULL || saved == NULL
        || !process->elf_image || process->kill_requested) {
        return false;
    }
    uint64_t signal_number = 0;
    int32_t code = 0x80; /* SI_KERNEL */
    uint64_t address = frame->instruction_pointer;
    uint64_t cr2 = 0;
    switch (vector) {
    case 0: signal_number = 8; code = 1; break;          /* FPE_INTDIV */
    case 1: signal_number = 5; code = 2; break;          /* TRAP_TRACE */
    case 3: signal_number = 5; break;
    case 4: case 5: case 13: signal_number = 11; address = 0; break;
    case 6: signal_number = 4; code = 2; break;          /* ILL_ILLOPN */
    case 12: signal_number = 7; address = 0; break;      /* SIGBUS */
    case 14:
        __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
        signal_number = 11;
        code = (error & 1) != 0 ? 2 : 1;  /* SEGV_ACCERR, SEGV_MAPERR */
        address = cr2;
        break;
    case 16: case 19: signal_number = 8; code = 0; break;
    case 17: signal_number = 7; code = 1; break;         /* BUS_ADRALN */
    default: return false;
    }
    uint64_t signal_index = signal_number - 1;
    struct linux_signal_action action = process->signal_actions[signal_index];
    if (action.handler <= LINUX_SIG_IGN
        || (thread->signal_mask & (1ULL << signal_index)) != 0) {
        return false;
    }
    struct user_register_set regs = {
        .r8 = saved->r8, .r9 = saved->r9, .r10 = saved->r10,
        .r11 = saved->r11, .r12 = saved->r12, .r13 = saved->r13,
        .r14 = saved->r14, .r15 = saved->r15, .rdi = saved->rdi,
        .rsi = saved->rsi, .rbp = saved->rbp, .rbx = saved->rbx,
        .rdx = saved->rdx, .rax = saved->rax, .rcx = saved->rcx,
        .rsp = frame->stack_pointer, .rip = frame->instruction_pointer,
        .rflags = frame->flags, .cs = frame->code_segment,
    };
    uint8_t info[LINUX_SIGINFO_SIZE] = {0};
    *(int32_t *)info = (int32_t)signal_number;
    *(int32_t *)(info + 8) = code;
    *(uint64_t *)(info + 16) = address;
    uint64_t old_mask = thread->signal_mask;
    if (!user_signal_setup(thread, signal_number, &action, &regs, info,
                           vector, error, cr2, old_mask)) {
        return false;
    }
    user_signal_entered(process, thread, signal_index, &action);
    saved->rdi = regs.rdi;
    saved->rsi = regs.rsi;
    saved->rdx = regs.rdx;
    saved->rax = regs.rax;
    frame->instruction_pointer = regs.rip;
    frame->code_segment = regs.cs;
    frame->stack_pointer = regs.rsp;
    frame->stack_segment = USER_USER_DATA_SELECTOR;
    frame->flags = (regs.rflags & USER_RFLAGS_ALLOWED) | USER_RFLAGS_FORCED;
    return true;
}

static bool user_signal_default_ignored(uint64_t signal_number) {
    return signal_number == LINUX_SIGCHLD || signal_number == LINUX_SIGCONT
        || signal_number == LINUX_SIGURG || signal_number == LINUX_SIGWINCH;
}

bool user_linux_signal_deliver(void *saved_registers) {
    struct linux_syscall_frame *frame = saved_registers;
    struct user_process *process = scheduler_current_context();
    struct user_thread *thread = user_current_thread(process);
    if (frame == NULL || process == NULL || thread == NULL) {
        return false;
    }
    if (process->kill_requested) {
        frame->rax = 128 + LINUX_SIGKILL;
        return true;
    }
    if (process->group_exit) {
        frame->rax = process->group_status;
        return true;
    }

    for (;;) {
        uint64_t deliverable = __atomic_load_n(&thread->pending_signals,
                                               __ATOMIC_RELAXED)
            & ~thread->signal_mask;
        if (deliverable == 0) {
            if (thread->suspend_restore) {
                thread->signal_mask = thread->suspend_mask;
                thread->suspend_restore = false;
            }
            return false;
        }
        uint64_t signal_index = (uint64_t)__builtin_ctzll(deliverable);
        uint64_t signal_bit = 1ULL << signal_index;
        __atomic_fetch_and(&thread->pending_signals, ~signal_bit,
                           __ATOMIC_RELAXED);
        struct linux_signal_action action =
            process->signal_actions[signal_index];
        uint64_t signal_number = signal_index + 1;
        if (action.handler == LINUX_SIG_IGN
            || (action.handler == 0
                && user_signal_default_ignored(signal_number))) {
            continue;
        }
        if (action.handler == 0) {
            frame->rax = 128 + signal_number;
            return true;
        }

        uint8_t info[LINUX_SIGINFO_SIZE] = {0};
        *(int32_t *)info = (int32_t)signal_number; /* si_code SI_USER */
        uint64_t old_mask = thread->suspend_restore ? thread->suspend_mask
                                                    : thread->signal_mask;
        struct user_register_set regs;
        user_syscall_registers(frame, &regs);
        if (thread->full_return) {
            /* rt_sigreturn just set them: a second signal keeps them. */
            regs.rcx = thread->full.rcx;
            regs.r11 = thread->full.r11;
            regs.cs = thread->full.cs;
        }
        if (!user_signal_setup(thread, signal_number, &action, &regs, info,
                               0, 0, 0, old_mask)) {
            frame->rax = 128 + signal_number;
            return true;
        }
        thread->suspend_restore = false;
        user_signal_entered(process, thread, signal_index, &action);
        (void)signal_bit;
        user_syscall_set_registers(thread, frame, &regs);
        return false;
    }
}

static bool user_finish_process(struct user_process *process, uint64_t status,
                                uint64_t kernel_address_space,
                                uint64_t *process_id, uint64_t *exit_status) {
    if (process == NULL || process_id == NULL || exit_status == NULL) {
        return false;
    }
    while (process->active_threads > 1) {
        uint64_t flags;
        __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
        /* A kill interrupts this thread too; here it must still wait for
           the others to end. */
        scheduler_clear_interrupt();
        if (process->active_threads > 1) {
            (void)scheduler_block_current_locked(process);
        }
        if ((flags & (1u << 9)) != 0) {
            __asm__ volatile ("sti" : : : "memory");
        }
    }
    size_t thread_slot = scheduler_current_slot();
    if (thread_slot < SCHEDULER_TASK_CAPACITY) {
        user_threads[thread_slot] = (struct user_thread) {0};
    }
    process->active_threads = 0;
    user_close_all_files(process);
    scheduler_set_current_context(NULL);
    process->state = USER_PROCESS_EXITED;
    process->kill_requested = false;
    process->group_exit = false;
    scheduler_clear_interrupt();
    desktop_app_process_exited(process->id);
    sound_process_exited(process->id);
    user_orphan_children(process->id);
    if (process->faulted) {
        status = process->fault_status;
    }
    bool image_freed = true;
    for (size_t i = 0; i < process->image_segment_count; i++) {
        const struct user_image_segment *segment = &process->image_segments[i];
        if (!release_user_pages(segment->base,
                                process->image_pages + segment->page_index,
                                segment->page_count, segment->page_count)) {
            image_freed = false;
        }
    }
    if (image_freed) {
        process->image_segment_count = 0;
        process->image_page_count = 0;
    }
    bool stack_freed = release_user_pages(USER_STACK_BASE,
                                           process->stack_pages,
                                           USER_STACK_PAGES, USER_STACK_PAGES);
    bool heap_freed = release_user_pages(process->heap_base, process->heap_pages,
                                          process->heap_page_count,
                                          process->heap_page_count);
    if (heap_freed) {
        process->heap_page_count = 0;
    }
    bool mmap_freed = release_mmap_pages(process, 0, USER_MMAP_MAX_PAGES);
    /* The mmap directories (and any chunk left) go too. */
    if (mmap_freed) {
        mmap_freed = user_free_mmap_physical(process, false);
    }
    bool address_space_freed = restore_kernel_address_space(
        kernel_address_space, process->address_space);
    if (address_space_freed) {
        process->address_space = 0;
    }
    *process_id = process->id;
    *exit_status = status;
    return image_freed && stack_freed && heap_freed && mmap_freed
        && address_space_freed;
}

/*
 * argv for a program started from the desktop: argv[0] is its path, then
 * the typed arguments split at spaces; "double quotes" keep spaces.
 */
/* Appends "NAME=value" (value may be NULL for "") to the environment. */
static bool user_start_environment(struct user_exec_vectors *vectors,
                                   const char *name, const char *value,
                                   const char *more) {
    if (vectors->environment_count == USER_EXEC_VECTOR_MAX) {
        return false;
    }
    size_t start = vectors->string_size;
    const char *parts[3] = {name, value, more};
    for (size_t p = 0; p < 3; p++) {
        for (size_t i = 0; parts[p] != NULL && parts[p][i] != '\0'; i++) {
            if (vectors->string_size + 2 > USER_EXEC_STRING_MAX) {
                vectors->string_size = start;
                return false;
            }
            vectors->strings[vectors->string_size++] = parts[p][i];
        }
    }
    vectors->strings[vectors->string_size++] = '\0';
    vectors->environment_offsets[vectors->environment_count++] =
        (uint16_t)start;
    return true;
}

/*
 * The environment of a program started from the desktop or a shell
 * (docs/linux-programs.md): HOME is its own storage folder when it is
 * confined (created here, as that is the one place it may write), else
 * the account's home; USER, PATH and TERM as a Linux program expects.
 */
static void user_build_start_environment(
    struct user_exec_vectors *vectors,
    const struct permission_identity *identity) {
    char home[USER_FILE_PATH_CAPACITY];
    const char *name = user_identity_name(identity);
    user_identity_home(identity, home, sizeof(home), true);
    (void)user_start_environment(vectors, "HOME=", home, NULL);
    /* OPOS has no /tmp: a confined program keeps its temporary files in
       <home>/tmp, which TMPDIR names (programs fall back to /tmp
       without it). */
    if (identity->confined && identity->private_path[0] != '\0') {
        static const char tmp[] = "/tmp";
        size_t length = 0;
        while (home[length] != '\0') {
            length++;
        }
        if (length + sizeof(tmp) <= sizeof(home)) {
            for (size_t i = 0; i < sizeof(tmp); i++) {
                home[length + i] = tmp[i];
            }
            (void)vfs_create_directory(home, length + sizeof(tmp) - 1);
            (void)user_start_environment(vectors, "TMPDIR=", home, NULL);
        }
    }
    if (name != NULL) {
        (void)user_start_environment(vectors, "USER=", name, NULL);
        (void)user_start_environment(vectors, "LOGNAME=", name, NULL);
    }
    (void)user_start_environment(vectors, "PATH=/bin", NULL, NULL);
    (void)user_start_environment(vectors, "TERM=xterm", NULL, NULL);
}

static bool user_build_start_vectors(struct user_exec_vectors *vectors,
                                     const char *exec_path,
                                     size_t exec_path_length,
                                     const char *arguments,
                                     size_t arguments_length,
                                     const struct permission_identity *identity,
                                     bool environment) {
    *vectors = (struct user_exec_vectors) {0};
    if (exec_path == NULL || exec_path_length + 1 > USER_EXEC_STRING_MAX) {
        return false;
    }
    vectors->argument_offsets[vectors->argument_count++] = 0;
    for (size_t i = 0; i < exec_path_length; i++) {
        vectors->strings[vectors->string_size++] = exec_path[i];
    }
    vectors->strings[vectors->string_size++] = '\0';
    size_t i = 0;
    while (arguments != NULL && i < arguments_length) {
        if (arguments[i] == ' ') {
            i++;
            continue;
        }
        if (vectors->argument_count == USER_EXEC_VECTOR_MAX) {
            return false;
        }
        vectors->argument_offsets[vectors->argument_count++] =
            (uint16_t)vectors->string_size;
        bool quoted = false;
        for (; i < arguments_length; i++) {
            char c = arguments[i];
            if (c == '"') {
                quoted = !quoted;
                continue;
            }
            if (c == ' ' && !quoted) {
                break;
            }
            if (c == '\0') {
                continue;
            }
            if (vectors->string_size + 2 > USER_EXEC_STRING_MAX) {
                return false;
            }
            vectors->strings[vectors->string_size++] = c;
        }
        vectors->strings[vectors->string_size++] = '\0';
    }
    if (environment) {
        user_build_start_environment(vectors, identity);
    }
    return true;
}

static bool user_process_run_image(enum user_program program,
                                   const uint8_t *image_data,
                                   size_t elf_image_size,
                                   const char *initial_cwd,
                                   size_t initial_cwd_length,
                                   const char *initial_execfn,
                                   size_t initial_execfn_length,
                                   const struct permission_identity *identity,
                                   const char *arguments,
                                   size_t arguments_length,
                                   uint64_t *process_id,
                                   uint64_t *exit_status) {
    size_t task_slot = scheduler_current_slot();
    if (task_slot >= SCHEDULER_TASK_CAPACITY || process_id == NULL
        || exit_status == NULL || scheduler_current_context() != NULL
        || user_threads[task_slot].active
        || next_process_id == 0
        || !process_resource_state_clean(&process_slots[task_slot])
        || ((image_data == NULL) != (elf_image_size == 0))
        || (initial_cwd == NULL && initial_cwd_length != 0)
        || initial_cwd_length >= USER_FILE_PATH_CAPACITY
        || ((initial_execfn == NULL) != (initial_execfn_length == 0))
        || initial_execfn_length >= USER_FILE_PATH_CAPACITY
        || (program != USER_PROGRAM_DEMO && program != USER_PROGRAM_FAULT_TEST
            && program != USER_PROGRAM_NX_TEST && program != USER_PROGRAM_INPUT_TEST
            && program != USER_PROGRAM_SHELL && program != USER_PROGRAM_MODULE_ELF
            && program != USER_PROGRAM_LINUX_READ_TEST
            && program != USER_PROGRAM_FILE_TEST
            && program != USER_PROGRAM_PREEMPT_TEST
            && program != USER_PROGRAM_SPAWN_TEST)) {
        return false;
    }

    process_slots[task_slot] = (struct user_process) {0};
    struct user_process *process = &process_slots[task_slot];
    /* Started by the person at the keyboard, or inherited from the
       parent program. */
    process->identity = identity != NULL ? *identity
                                         : permission_session_identity();
    permission_apply_program(&process->identity, initial_execfn,
                             initial_execfn_length, image_data,
                             elf_image_size);
    user_set_process_name(process, initial_execfn, initial_execfn_length);
    static const char default_cwd[] = "/";
    const char *cwd = initial_cwd != NULL ? initial_cwd : default_cwd;
    size_t cwd_length = initial_cwd != NULL
        ? initial_cwd_length : sizeof(default_cwd) - 1;
    process->cwd_length = cwd_length;
    for (size_t i = 0; i < cwd_length; i++) {
        process->cwd[i] = cwd[i];
    }

    const uint8_t *program_start;
    const uint8_t *program_end;
    bool is_elf_image = program == USER_PROGRAM_MODULE_ELF;
    uintptr_t entry_point = USER_APP_MIN_ADDRESS;
    size_t program_size;
    struct elf_load_plan elf_plan = {0};
    struct elf_load_plan interpreter_plan = {0};
    size_t interpreter_size = 0;
    uint8_t *interpreter_image = NULL;
    if (is_elf_image) {
        if (image_data == NULL) {
            image_data = user_elf_image;
            elf_image_size = user_elf_image_size;
        }
        if (image_data == NULL || elf_image_size == 0) {
            return false;
        }
        program_start = image_data;
        program_size = elf_image_size;
        if (!elf_inspect_user_image(program_start, program_size, PAGE_SIZE,
                                    USER_PIE_BASE, USER_APP_MIN_ADDRESS,
                                    USER_MMAP_DEFAULT, &elf_plan)) {
            return false;
        }
        entry_point = elf_plan.entry_point;
        if (elf_plan.has_interpreter) {
            /* Dynamically linked images start in their PT_INTERP program,
               exactly as they do after execve. */
            if (user_read_image(USER_IMAGE_INTERPRETER, task_slot,
                                elf_plan.interpreter_path,
                                elf_plan.interpreter_path_length,
                                &interpreter_image, &interpreter_size) != 0
                || !elf_inspect_user_interpreter(
                    interpreter_image, interpreter_size,
                    PAGE_SIZE, USER_MMAP_DEFAULT, USER_MMAP_DEFAULT,
                    USER_STACK_BASE,
                    &interpreter_plan)) {
                return false;
            }
            entry_point = interpreter_plan.entry_point;
        }
    } else {
        switch (program) {
        case USER_PROGRAM_DEMO:
            program_start = user_program_start;
            program_end = user_program_end;
            break;
        case USER_PROGRAM_FAULT_TEST:
            program_start = user_fault_program_start;
            program_end = user_fault_program_end;
            break;
        case USER_PROGRAM_NX_TEST:
            program_start = user_nx_program_start;
            program_end = user_nx_program_end;
            break;
        case USER_PROGRAM_INPUT_TEST:
            program_start = user_input_program_start;
            program_end = user_input_program_end;
            break;
        case USER_PROGRAM_SHELL:
            program_start = user_shell_program_start;
            program_end = user_shell_program_end;
            break;
        case USER_PROGRAM_LINUX_READ_TEST:
            program_start = user_linux_read_program_start;
            program_end = user_linux_read_program_end;
            break;
        case USER_PROGRAM_FILE_TEST:
            program_start = user_file_program_start;
            program_end = user_file_program_end;
            break;
        case USER_PROGRAM_PREEMPT_TEST:
            program_start = user_preempt_program_start;
            program_end = user_preempt_program_end;
            break;
        case USER_PROGRAM_SPAWN_TEST:
            program_start = user_spawn_program_start;
            program_end = user_spawn_program_end;
            break;
        default:
            return false;
        }
        program_size = (size_t)(program_end - program_start);
        if (program_size == 0 || program_size > PAGE_SIZE) {
            return false;
        }
        elf_plan.segment_count = 1;
        elf_plan.total_page_count = 1;
        elf_plan.executable_segment = 0;
        elf_plan.segments[0] = (struct elf_load_segment) {
            .address = USER_APP_MIN_ADDRESS,
            .mapping_base = USER_APP_MIN_ADDRESS,
            .file_size = program_size,
            .memory_size = program_size,
            .page_count = 1,
            .flags = ELF_SEGMENT_READ | ELF_SEGMENT_EXECUTE,
        };
    }

    struct user_load_pages *load = user_load_pages_begin(task_slot);
    if (load == NULL) {
        return false;
    }
    uint64_t *image_physical = load->image_physical;
    uint8_t **image_buffers = load->image_buffers;
    uint64_t *interpreter_physical = load->interpreter_physical;
    uint8_t **interpreter_buffers = load->interpreter_buffers;
    uint64_t stack_physical[USER_STACK_PAGES] = {0};
    uint8_t *stack_buffers[USER_STACK_PAGES] = {0};
    if (!allocate_user_pages(elf_plan.total_page_count,
                             image_physical, image_buffers)
        || !allocate_user_pages(interpreter_plan.total_page_count,
                                interpreter_physical, interpreter_buffers)
        || !allocate_user_pages(USER_STACK_PAGES, stack_physical,
                                stack_buffers)) {
        release_user_pages(0, image_physical,
                           elf_plan.total_page_count, 0);
        release_user_pages(0, interpreter_physical,
                           interpreter_plan.total_page_count, 0);
        release_user_pages(0, stack_physical, USER_STACK_PAGES, 0);
        return false;
    }

    zero_user_pages(elf_plan.total_page_count, image_buffers);
    zero_user_pages(interpreter_plan.total_page_count, interpreter_buffers);
    zero_user_pages(USER_STACK_PAGES, stack_buffers);
    if (is_elf_image) {
        if (!elf_load_user_image(program_start, program_size, &elf_plan,
                                 image_buffers, elf_plan.total_page_count,
                                 PAGE_SIZE)
            || (elf_plan.has_interpreter
                && !elf_load_user_image(
                    interpreter_image, interpreter_size,
                    &interpreter_plan, interpreter_buffers,
                    interpreter_plan.total_page_count, PAGE_SIZE))) {
            release_user_pages(0, image_physical,
                               elf_plan.total_page_count, 0);
            release_user_pages(0, interpreter_physical,
                               interpreter_plan.total_page_count, 0);
            release_user_pages(0, stack_physical, USER_STACK_PAGES, 0);
            return false;
        }
    } else {
        for (size_t i = 0; i < program_size; i++) {
            image_buffers[0][i] = program_start[i];
        }
    }

    uint64_t kernel_address_space = paging_kernel_address_space();
    if (!paging_address_space_create(&process->address_space)) {
        release_user_pages(0, image_physical,
                           elf_plan.total_page_count, 0);
        release_user_pages(0, interpreter_physical,
                           interpreter_plan.total_page_count, 0);
        release_user_pages(0, stack_physical, USER_STACK_PAGES, 0);
        return false;
    }
    if (!scheduler_activate_current_address_space(process->address_space)) {
        bool address_space_freed =
            paging_address_space_destroy(process->address_space);
        if (address_space_freed) {
            process->address_space = 0;
        }
        bool image_freed = release_user_pages(
            0, image_physical, elf_plan.total_page_count, 0);
        image_freed = release_user_pages(
            0, interpreter_physical, interpreter_plan.total_page_count, 0)
            && image_freed;
        bool stack_freed = release_user_pages(0, stack_physical, USER_STACK_PAGES, 0);
        if (!address_space_freed || !image_freed || !stack_freed) {
            console_write_string("OPOS: failed to clean up process address space\n");
        }
        return false;
    }

    size_t image_mapped[ELF_MAX_LOAD_SEGMENTS] = {0};
    size_t interpreter_mapped[ELF_MAX_LOAD_SEGMENTS] = {0};
    bool all_image_mapped = map_elf_plan(&elf_plan, image_physical,
                                         image_mapped)
        && (!elf_plan.has_interpreter
            || map_elf_plan(&interpreter_plan, interpreter_physical,
                            interpreter_mapped));
    bool stack_mapped = all_image_mapped
        && map_user_pages(USER_STACK_BASE, stack_physical, USER_STACK_PAGES,
                          PAGING_USER | PAGING_WRITABLE | PAGING_NO_EXECUTE)
               == USER_STACK_PAGES;
    bool permissions_valid = stack_mapped
        && elf_plan_permissions_valid(&elf_plan)
        && (!elf_plan.has_interpreter
            || elf_plan_permissions_valid(&interpreter_plan))
        && paging_user_range_valid(USER_STACK_BASE,
                                   USER_STACK_PAGES * PAGE_SIZE, true, false)
        && !paging_user_range_valid(USER_STACK_BASE,
                                    USER_STACK_PAGES * PAGE_SIZE, false, true);
    if (!permissions_valid) {
        bool image_freed = release_elf_plan_pages(
            &elf_plan, image_physical, image_mapped);
        image_freed = release_elf_plan_pages(
            &interpreter_plan, interpreter_physical, interpreter_mapped)
            && image_freed;
        bool stack_freed = release_user_pages(USER_STACK_BASE, stack_physical,
                                              USER_STACK_PAGES,
                                              stack_mapped ? USER_STACK_PAGES
                                                           : 0);
        bool address_space_freed =
            restore_kernel_address_space(kernel_address_space,
                                         process->address_space);
        if (address_space_freed) {
            process->address_space = 0;
        }
        if (!image_freed || !stack_freed || !address_space_freed) {
            console_write_string("OPOS: failed to clean up process address space\n");
        }
        return false;
    }

    /* The kernel's built-in test programs (kernel/user.S, not ELF) use
       fixed addresses in the stack's top page from before the stack
       moved up; that page is also mapped where it was. They never fork
       or exec, and the mapping goes with their address space. */
    if (!is_elf_image
        && !paging_map_page(USER_LEGACY_STACK_ADDRESS,
                            stack_physical[USER_STACK_ARGUMENT_PAGE],
                            PAGING_USER | PAGING_WRITABLE
                                | PAGING_NO_EXECUTE)) {
        console_write_string("OPOS: built-in program stack alias failed\n");
    }

    uintptr_t initial_stack = USER_STACK_TOP;
    if (is_elf_image) {
        /* argv[0] is the executable path; an interpreter also gets
           AT_BASE. */
        static struct user_exec_vectors start_vectors[SCHEDULER_TASK_CAPACITY];
        struct user_exec_vectors *vectors = &start_vectors[task_slot];
        initial_stack = user_build_start_vectors(
                vectors, initial_execfn, initial_execfn_length, arguments,
                arguments_length, &process->identity,
                /* Kernel-shell self-tests check an empty environment. */
                identity != NULL)
            ? user_prepare_exec_stack(stack_buffers[USER_STACK_ARGUMENT_PAGE], &elf_plan, vectors,
                                      USER_MMAP_DEFAULT, NULL, 0)
            : 0;
    }
    if (initial_stack != 0
        && !user_mmap_prepare_interpreter(process, &interpreter_plan)) {
        initial_stack = 0;
    }
    if (initial_stack == 0) {
        (void)user_free_mmap_physical(process, false);
        bool image_freed = release_elf_plan_pages(
            &elf_plan, image_physical, image_mapped);
        image_freed = release_elf_plan_pages(
            &interpreter_plan, interpreter_physical, interpreter_mapped)
            && image_freed;
        bool stack_freed = release_user_pages(USER_STACK_BASE, stack_physical,
                                              USER_STACK_PAGES,
                                              USER_STACK_PAGES);
        bool address_space_freed = restore_kernel_address_space(
            kernel_address_space, process->address_space);
        if (address_space_freed) {
            process->address_space = 0;
        }
        if (!image_freed || !stack_freed || !address_space_freed) {
            console_write_string("OPOS: failed to clean up invalid initial stack\n");
        }
        return false;
    }
    process->id = __atomic_fetch_add(&next_process_id, 1, __ATOMIC_RELAXED);
    process->state = USER_PROCESS_RUNNING;
    process->active_threads = 1;
    process->elf_image = is_elf_image;
    const struct elf_load_segment *writable = is_elf_image
        ? &elf_plan.segments[elf_plan.writable_segment] : NULL;
    process->initial_break = writable != NULL
        ? writable->address + writable->memory_size : 0;
    process->current_break = process->initial_break;
    process->heap_base = is_elf_image
        ? (process->initial_break + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1) : 0;
    process->image_segment_count = elf_plan.segment_count;
    process->image_page_count = elf_plan.total_page_count;
    for (size_t i = 0; i < elf_plan.segment_count; i++) {
        process->image_segments[i] = (struct user_image_segment) {
            .base = elf_plan.segments[i].mapping_base,
            .page_index = elf_plan.segments[i].page_index,
            .page_count = elf_plan.segments[i].page_count,
            .flags = elf_plan.segments[i].flags,
        };
    }
    for (size_t i = 0; i < elf_plan.total_page_count; i++) {
        process->image_pages[i] = image_physical[i];
    }
    user_mmap_record_interpreter(process, &interpreter_plan,
                                 interpreter_physical);
    for (size_t i = 0; i < USER_STACK_PAGES; i++) {
        process->stack_pages[i] = stack_physical[i];
    }
    user_threads[task_slot] = (struct user_thread) {
        .active = true,
        .id = process->id,
        .process = process,
    };
    scheduler_set_current_context(process);
    scheduler_set_user_fs_base(0);
    scheduler_set_user_gs_base(0);
    scheduler_set_user_tls((const uint64_t[3]){0, 0, 0});
    scheduler_reset_fpu_state();
    uint64_t status = user_enter(entry_point, initial_stack);
    return user_finish_process(process, status, kernel_address_space,
                               process_id, exit_status);
}

bool user_process_run(enum user_program program, uint64_t *process_id,
                      uint64_t *exit_status) {
    static const char default_execfn[] = "opos-app";
    return user_process_run_image(
        program, NULL, 0, NULL, 0,
        program == USER_PROGRAM_MODULE_ELF ? default_execfn : NULL,
        program == USER_PROGRAM_MODULE_ELF ? sizeof(default_execfn) - 1 : 0,
                                  NULL, NULL, 0, process_id, exit_status);
}

bool user_process_run_elf(const uint8_t *image, size_t image_size,
                          uint64_t *process_id, uint64_t *exit_status) {
    static const char default_execfn[] = "opos-app";
    return user_process_run_elf_path(image, image_size, default_execfn,
                                     sizeof(default_execfn) - 1,
                                     process_id, exit_status);
}

bool user_process_run_elf_path(const uint8_t *image, size_t image_size,
                               const char *exec_path, size_t exec_path_length,
                               uint64_t *process_id, uint64_t *exit_status) {
    return user_process_run_elf_args(image, image_size, exec_path,
                                     exec_path_length, NULL, 0, process_id,
                                     exit_status);
}

bool user_process_run_elf_args(const uint8_t *image, size_t image_size,
                               const char *exec_path, size_t exec_path_length,
                               const char *arguments, size_t arguments_length,
                               uint64_t *process_id, uint64_t *exit_status) {
    if (image == NULL || image_size == 0) {
        return false;
    }
    return user_process_run_image(USER_PROGRAM_MODULE_ELF, image, image_size,
                                  NULL, 0, exec_path, exec_path_length,
                                  NULL, arguments, arguments_length,
                                  process_id, exit_status);
}

enum user_run_result user_process_run_file(
    const char *path, size_t path_length, const char *arguments,
    size_t arguments_length, const struct permission_identity *identity,
    uint64_t *process_id, uint64_t *exit_status) {
    if (path == NULL || path_length == 0
        || path_length >= USER_FILE_PATH_CAPACITY) {
        return USER_RUN_NOT_FOUND;
    }
    uint8_t *image = NULL;
    size_t size = 0;
    int64_t read_result = user_read_exec_image(
        scheduler_current_slot(), path, path_length, &image, &size);
    if (read_result != 0) {
        return read_result == -7 ? USER_RUN_TOO_LARGE
             : read_result == -12 ? USER_RUN_FAILED
             : USER_RUN_NOT_FOUND;
    }
    if (size < 4 || image[0] != 0x7f || image[1] != 'E' || image[2] != 'L'
        || image[3] != 'F') {
        return USER_RUN_NOT_PROGRAM;
    }
    bool started = user_process_run_image(USER_PROGRAM_MODULE_ELF, image,
                                          size, NULL, 0, path, path_length,
                                          identity, arguments,
                                          arguments_length, process_id,
                                          exit_status);
    user_image_buffers_trim(scheduler_current_slot());
    return started ? USER_RUN_STARTED : USER_RUN_FAILED;
}

bool user_process_kill(uint64_t process_id) {
    if (process_id == 0) {
        return false;
    }
    for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY; i++) {
        if (process_slots[i].state == USER_PROCESS_RUNNING
            && process_slots[i].id == process_id) {
            process_slots[i].kill_requested = true;
            user_process_interrupt_threads(&process_slots[i]);
            return true;
        }
    }
    return false;
}

/* Sets the signal on one thread of the process that does not block it
   (else the first), and wakes its threads so a wait can end. */
static bool user_process_signal_one(struct user_process *process,
                                    uint64_t signal_number) {
    uint64_t bit = 1ULL << (signal_number - 1);
    struct user_thread *target = NULL;
    for (size_t slot = 0; slot < SCHEDULER_TASK_CAPACITY; slot++) {
        struct user_thread *thread = &user_threads[slot];
        if (!thread->active || thread->process != process) {
            continue;
        }
        if (target == NULL || ((target->signal_mask & bit) != 0
                               && (thread->signal_mask & bit) == 0)) {
            target = thread;
        }
    }
    if (target == NULL) {
        return false;
    }
    __atomic_fetch_or(&target->pending_signals, bit, __ATOMIC_RELAXED);
    return true;
}

bool user_process_signal(uint64_t process_id, uint64_t signal_number) {
    if (process_id == 0 || signal_number == 0
        || signal_number > LINUX_SIGNAL_COUNT) {
        return false;
    }
    /* The process, then its fork children, theirs, and so on: what a
       shell would put in the foreground process group. */
    uint64_t group[SCHEDULER_TASK_CAPACITY];
    size_t group_count = 0;
    group[group_count++] = process_id;
    bool sent = false;
    for (size_t next = 0; next < group_count; next++) {
        for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY; i++) {
            if (process_slots[i].state == USER_PROCESS_RUNNING
                && process_slots[i].id == group[next]
                && user_process_signal_one(&process_slots[i],
                                           signal_number)) {
                sent = true;
            }
        }
        for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY - 1; i++) {
            if (child_jobs[i].state == USER_CHILD_RUNNING
                && child_jobs[i].parent_process_id == group[next]
                && child_jobs[i].process_id != 0
                && group_count < SCHEDULER_TASK_CAPACITY) {
                group[group_count++] = child_jobs[i].process_id;
            }
        }
    }
    return sent;
}

/* The running process with this id, or NULL. */
static struct user_process *user_running_process(uint64_t process_id) {
    for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY; i++) {
        if (process_slots[i].state == USER_PROCESS_RUNNING
            && process_slots[i].id == process_id) {
            return &process_slots[i];
        }
    }
    return NULL;
}

/*
 * Processes of one program: the same account and the same private
 * folder. They can already change each other's files, so they may
 * signal each other too (wineserver signals the Wine processes it
 * serves, which it did not start).
 */
static bool user_same_program(const struct user_process *a,
                              const struct user_process *b) {
    const struct permission_identity *x = &a->identity;
    const struct permission_identity *y = &b->identity;
    if (x->account != y->account || !x->confined || !y->confined
        || x->private_path[0] == '\0') {
        return false;
    }
    for (size_t i = 0; i < sizeof(x->private_path); i++) {
        if (x->private_path[i] != y->private_path[i]) {
            return false;
        }
        if (x->private_path[i] == '\0') {
            return true;
        }
    }
    return true;
}

/* True when sender may signal the running process receiver: itself, a
   process it started (at any depth), or one of the same program. */
static bool user_may_signal(const struct user_process *sender,
                            const struct user_process *receiver) {
    if (sender == receiver || user_same_program(sender, receiver)) {
        return true;
    }
    uint64_t id = receiver->id;
    for (size_t depth = 0; depth < SCHEDULER_TASK_CAPACITY; depth++) {
        size_t i = 0;
        while (i < SCHEDULER_TASK_CAPACITY - 1
               && !(child_jobs[i].state == USER_CHILD_RUNNING
                    && child_jobs[i].process_id == id)) {
            i++;
        }
        if (i == SCHEDULER_TASK_CAPACITY - 1) {
            return false;
        }
        id = child_jobs[i].parent_process_id;
        if (id == sender->id) {
            return true;
        }
    }
    return false;
}

/*
 * kill. A process may signal itself, the processes it started (fork
 * or spawn, at any depth) and those of the same program
 * (user_same_program); others give EPERM. Each process is its own
 * process group, so -pid means pid; 0 means the caller and its
 * descendants, -1 only the descendants. With no job control, the stop
 * signals (SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU) are accepted and do
 * nothing. SIGKILL ends the process at once, even without a system call.
 */
static int64_t user_linux_kill(struct user_process *process,
                               int64_t target, uint64_t signal_number) {
    if (signal_number > LINUX_SIGNAL_COUNT) {
        return -22;
    }
    uint64_t tree[SCHEDULER_TASK_CAPACITY];
    size_t tree_count = 0;
    tree[tree_count++] = process->id;
    for (size_t next = 0; next < tree_count; next++) {
        for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY - 1; i++) {
            if (child_jobs[i].state == USER_CHILD_RUNNING
                && child_jobs[i].parent_process_id == tree[next]
                && child_jobs[i].process_id != 0
                && tree_count < SCHEDULER_TASK_CAPACITY) {
                tree[tree_count++] = child_jobs[i].process_id;
            }
        }
    }
    size_t first = 0;
    size_t end = tree_count;
    if (target < -1) {
        target = -target;
    }
    if (target > 0) {
        size_t found = tree_count;
        for (size_t i = 0; i < tree_count; i++) {
            if (tree[i] == (uint64_t)target) {
                found = i;
                break;
            }
        }
        if (found == tree_count) {
            struct user_process *receiver =
                user_running_process((uint64_t)target);
            if (receiver == NULL) {
                return -3;
            }
            if (!user_same_program(process, receiver)) {
                return -1;
            }
            if (signal_number == LINUX_SIGKILL) {
                (void)user_process_kill(receiver->id);
            } else if (signal_number != 0 && signal_number != 19
                       && signal_number != 20 && signal_number != 21
                       && signal_number != 22) {
                (void)user_process_signal_one(receiver, signal_number);
            }
            return 0;
        }
        first = found;
        end = found + 1;
    } else if (target == -1) {
        first = 1;
        if (tree_count == 1) {
            return -3;
        }
    }
    bool stop = signal_number == 19 || signal_number == 20
        || signal_number == 21 || signal_number == 22;
    if (signal_number == 0 || stop) {
        return 0;
    }
    for (size_t i = first; i < end; i++) {
        if (signal_number == LINUX_SIGKILL) {
            (void)user_process_kill(tree[i]);
            continue;
        }
        struct user_process *receiver = user_running_process(tree[i]);
        if (receiver != NULL) {
            (void)user_process_signal_one(receiver, signal_number);
        }
    }
    return 0;
}

bool user_process_signal_pending(uint64_t process_id,
                                 uint64_t signal_number) {
    if (signal_number == 0 || signal_number > LINUX_SIGNAL_COUNT) {
        return false;
    }
    uint64_t bit = 1ULL << (signal_number - 1);
    for (size_t slot = 0; slot < SCHEDULER_TASK_CAPACITY; slot++) {
        const struct user_thread *thread = &user_threads[slot];
        if (thread->active && thread->process != NULL
            && thread->process->id == process_id
            && (__atomic_load_n(&thread->pending_signals, __ATOMIC_RELAXED)
                & bit) != 0) {
            return true;
        }
    }
    return false;
}

bool user_current_signal_pending(void) {
    struct user_process *process = scheduler_current_context();
    struct user_thread *thread = user_current_thread(process);
    return thread != NULL
        && (__atomic_load_n(&thread->pending_signals, __ATOMIC_RELAXED)
            & ~thread->signal_mask) != 0;
}

size_t user_revoke_capabilities(size_t account,
                                const uint8_t program[32],
                                uint32_t capabilities) {
    size_t changed = 0;
    for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY; i++) {
        struct permission_identity *identity = &process_slots[i].identity;
        if (process_slots[i].state != USER_PROCESS_RUNNING
            || !identity->program_known || identity->account != account) {
            continue;
        }
        bool same = true;
        for (size_t j = 0; j < 32; j++) {
            same = same && identity->program[j] == program[j];
        }
        if (same) {
            identity->capabilities &= ~capabilities;
            identity->askable &= ~capabilities;
            changed++;
        }
    }
    return changed;
}

size_t user_process_kill_all(void) {
    size_t running = 0;
    for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY; i++) {
        if (process_slots[i].state == USER_PROCESS_RUNNING) {
            process_slots[i].kill_requested = true;
            user_process_interrupt_threads(&process_slots[i]);
            running++;
        }
    }
    return running;
}

bool user_current_killed(void) {
    const struct user_process *process = scheduler_current_context();
    return process != NULL && process->kill_requested;
}

uint64_t user_current_process_id(void) {
    const struct user_process *process = scheduler_current_context();
    return process != NULL ? process->id : 0;
}

uint64_t user_task_process_id(uint64_t task_id) {
    size_t slot;
    if (!scheduler_task_slot(task_id, &slot)
        || process_slots[slot].state != USER_PROCESS_RUNNING) {
        return 0;
    }
    return process_slots[slot].id;
}

size_t user_process_list(struct user_process_info *list, size_t capacity) {
    size_t count = 0;
    for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY && count < capacity;
         i++) {
        const struct user_process *process = &process_slots[i];
        if (process->state != USER_PROCESS_RUNNING) {
            continue;
        }
        struct user_process_info *info = &list[count++];
        *info = (struct user_process_info){
            .id = process->id,
            .threads = process->active_threads,
            .memory_pages = process->image_page_count
                + process->heap_page_count + 1,
        };
        for (size_t j = 0; j < sizeof(info->name); j++) {
            info->name[j] = process->name[j];
        }
        for (size_t chunk = user_mmap_next_chunk(process, 0);
             chunk < USER_MMAP_CHUNKS;
             chunk = user_mmap_next_chunk(process, chunk + 1)) {
            const struct user_mmap_entry *entries = user_mmap_chunk(process, chunk);
            for (size_t j = 0; entries != NULL && j < USER_MMAP_CHUNK_PAGES; j++) {
                if (entries[j].page != 0 && entries[j].page != USER_MMAP_RESERVED) {
                    info->memory_pages++;
                }
            }
        }
        for (size_t slot = 0; slot < SCHEDULER_TASK_CAPACITY; slot++) {
            if (user_threads[slot].active
                && user_threads[slot].process == process) {
                info->cpu_ticks += scheduler_task_run_ticks(slot);
            }
        }
    }
    return count;
}

void *user_preempt_check(void *interrupt_frame) {
    struct user_process *process = scheduler_current_context();
    if (interrupt_frame == NULL || process == NULL
        || (!process->kill_requested && !process->group_exit)) {
        return interrupt_frame;
    }
    /* The timer stub saves 15 registers below the exception frame. */
    struct exception_frame *frame = (struct exception_frame *)
        ((uint8_t *)interrupt_frame + 15 * sizeof(uint64_t));
    if ((frame->code_segment & 3) != 3) {
        return interrupt_frame;
    }
    if (process->kill_requested) {
        process->fault_status = 128 + LINUX_SIGKILL;
        process->faulted = true;
    } else {
        /* RAX, the first register the stub saved, is the exit status. */
        ((uint64_t *)interrupt_frame)[14] = process->group_status;
    }
    frame->instruction_pointer = (uintptr_t)user_exit_trampoline;
    frame->code_segment = KERNEL_CODE_SELECTOR;
    frame->flags = 0x202;
    frame->stack_pointer = (uintptr_t)(frame + 1);
    frame->stack_segment = KERNEL_DATA_SELECTOR;
    return interrupt_frame;
}

static void user_child_worker(void *argument) {
    struct user_child_job *job = argument;
    bool started;
    if (job->forked) {
        size_t task_slot = scheduler_current_slot();
        struct user_process *process = task_slot < SCHEDULER_TASK_CAPACITY
            ? &process_slots[task_slot] : NULL;
        uint64_t kernel_address_space = paging_kernel_address_space();
        if (process == NULL || process->state != USER_PROCESS_RUNNING
            || !scheduler_activate_current_address_space(
                    process->address_space)) {
            if (process != NULL) {
                user_close_all_files(process);
                user_discard_cloned_process(process);
                process->state = USER_PROCESS_EXITED;
            }
            started = false;
        } else {
            user_threads[task_slot] = (struct user_thread) {
                .active = true,
                .id = process->id,
                .process = process,
                .signal_mask = job->fork_signal_mask,
            };
            scheduler_set_current_context(process);
            scheduler_set_user_fs_base(job->fork_frame.fs_base);
            scheduler_set_user_gs_base(job->fork_gs_base);
            scheduler_set_user_tls(job->fork_tls);
            uint64_t status = user_linux_resume(&job->fork_frame,
                                                 job->fork_stack_pointer);
            started = user_finish_process(process, status,
                                           kernel_address_space,
                                           &job->process_id,
                                           &job->exit_status);
        }
    } else {
        uint8_t *image = NULL;
        size_t image_size = 0;
        if (job->elf_image
            && user_read_exec_image(scheduler_current_slot(), job->path,
                                    job->path_length, &image,
                                    &image_size) != 0) {
            started = false;
        } else {
            started = user_process_run_image(
                job->elf_image ? USER_PROGRAM_MODULE_ELF : job->program,
                image, image_size, job->cwd, job->cwd_length,
                job->elf_image ? job->path : NULL,
                job->elf_image ? job->path_length : 0,
                &job->identity, NULL, 0, &job->process_id,
                &job->exit_status);
        }
        user_image_buffers_trim(scheduler_current_slot());
    }

    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    job->started = started;
    if (job->parent_process_id == 0) {
        job->state = USER_CHILD_UNUSED;
    } else {
        job->state = USER_CHILD_FINISHED;
        struct user_process *parent =
            user_running_process(job->parent_process_id);
        if (parent != NULL) {
            (void)user_process_signal_one(parent, LINUX_SIGCHLD);
        }
        scheduler_wake_event(job);
        scheduler_wake_event(child_jobs);
    }
    if ((flags & (1u << 9)) != 0) {
        __asm__ volatile ("sti" : : : "memory");
    }
}

static void user_thread_worker(void *argument) {
    struct user_thread_job *job = argument;
    size_t slot = scheduler_current_slot();
    bool entered = job != NULL && job->active && job->process != NULL
        && slot < SCHEDULER_TASK_CAPACITY
        && scheduler_activate_current_address_space(job->process->address_space);
    if (entered) {
        user_threads[slot] = (struct user_thread) {
            .active = true,
            .id = job->thread_id,
            .process = job->process,
            .clear_child_tid = job->clear_child_tid,
            .robust_list = job->robust_list,
            .signal_mask = job->signal_mask,
        };
        scheduler_set_current_context(job->process);
        scheduler_set_user_fs_base(job->frame.fs_base);
        scheduler_set_user_gs_base(job->gs_base);
        scheduler_set_user_tls(job->tls);
        (void)user_linux_resume(&job->frame, job->stack_pointer);
    }

    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    if (job != NULL && job->process != NULL) {
        uintptr_t clear_child_tid = entered
            ? user_threads[slot].clear_child_tid : job->clear_child_tid;
        if (clear_child_tid != 0
            && paging_user_range_valid(clear_child_tid, sizeof(uint32_t),
                                       true, false)) {
            *(uint32_t *)clear_child_tid = 0;
            (void)user_futex_wake_locked(job->process, clear_child_tid, 1);
        }
        if (job->process->active_threads > 1) {
            job->process->active_threads--;
        }
        scheduler_wake_event(job->process);
    }
    if (slot < SCHEDULER_TASK_CAPACITY) {
        user_threads[slot] = (struct user_thread) {0};
    }
    scheduler_set_current_context(NULL);
    if (job != NULL) {
        *job = (struct user_thread_job) {0};
    }
    if ((flags & (1u << 9)) != 0) {
        __asm__ volatile ("sti" : : : "memory");
    }
}

static int64_t user_spawn_child(struct user_process *parent,
                                uint64_t program_selector,
                                const char *path, size_t path_length) {
    if (parent == NULL || program_selector > 1 || next_child_handle == 0) {
        return -22;
    }

    bool elf_image = program_selector == 1;
    char canonical_path[USER_FILE_PATH_CAPACITY];
    size_t canonical_length = 0;
    if (elf_image) {
        char absolute_path[USER_FILE_PATH_CAPACITY];
        size_t source_offset = path[0] == '/' ? 1 : 0;
        if (source_offset == path_length) {
            return -2;
        }
        size_t name_length = path_length - source_offset;
        if (name_length + 2 > sizeof(absolute_path)) {
            return -36;
        }
        absolute_path[0] = '/';
        for (size_t i = 0; i < name_length; i++) {
            absolute_path[i + 1] = path[source_offset + i];
        }
        canonical_length = permission_canonicalize(
            absolute_path, name_length + 1, canonical_path,
            sizeof(canonical_path));
        if (canonical_length == 0) {
            return -36;
        }
        if (!permission_program_may_run(&parent->identity, canonical_path,
                                        canonical_length)) {
            return -13;
        }
        struct vfs_metadata metadata;
        if (!vfs_stat(canonical_path, canonical_length, &metadata)
            || metadata.type != VFS_NODE_FILE) {
            return -2;
        }
        if (metadata.size > USER_EXEC_IMAGE_MAX) {
            return -7;
        }
    }

    struct user_child_job *job = NULL;
    for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY - 1; i++) {
        if (child_jobs[i].state == USER_CHILD_UNUSED) {
            job = &child_jobs[i];
            break;
        }
    }
    if (job == NULL) {
        return -12;
    }

    *job = (struct user_child_job) {
        .handle = __atomic_fetch_add(&next_child_handle, 1, __ATOMIC_RELAXED),
        .parent_process_id = parent->id,
        .program = USER_PROGRAM_PREEMPT_TEST,
        .path_length = canonical_length,
        .elf_image = elf_image,
        .cwd_length = parent->cwd_length,
        .identity = parent->identity,
        .state = USER_CHILD_RUNNING,
    };
    for (size_t i = 0; i < parent->cwd_length; i++) {
        job->cwd[i] = parent->cwd[i];
    }
    if (elf_image) {
        for (size_t i = 0; i <= canonical_length; i++) {
            job->path[i] = canonical_path[i];
        }
    }
    if (!scheduler_spawn(user_child_worker, job, &job->task_id)) {
        job->state = USER_CHILD_UNUSED;
        return -11;
    }
    return (int64_t)job->handle;
}

static int64_t user_wait_child(struct user_process *parent, uint64_t handle,
                               uint64_t *process_id) {
    if (parent == NULL || handle == 0 || process_id == NULL) {
        return -22;
    }

    for (;;) {
        uint64_t flags;
        __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
        struct user_child_job *job = NULL;
        for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY - 1; i++) {
            if (child_jobs[i].state != USER_CHILD_UNUSED
                && child_jobs[i].handle == handle
                && child_jobs[i].parent_process_id == parent->id) {
                job = &child_jobs[i];
                break;
            }
        }
        if (job == NULL) {
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return -10;
        }
        if (job->state == USER_CHILD_FINISHED) {
            bool started = job->started;
            uint64_t status = job->exit_status;
            *process_id = job->process_id;
            job->state = USER_CHILD_UNUSED;
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return started ? (int64_t)status : -5;
        }
        if (!scheduler_block_current_locked(job)) {
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return -5;
        }
        if ((flags & (1u << 9)) != 0) {
            __asm__ volatile ("sti" : : : "memory");
        }
    }
}

static int64_t user_wait_linux_child(struct user_process *parent,
                                     int64_t requested_process_id,
                                     uint32_t *wait_status, bool no_hang) {
    if (parent == NULL) {
        return -10;
    }
    /* Every process is its own group, and all children are in the
       caller's view of "my group": 0 and -group mean any child. */
    if (requested_process_id < -1 || requested_process_id == 0) {
        requested_process_id = -1;
    }
    for (;;) {
        uint64_t flags;
        __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
        struct user_child_job *finished = NULL;
        bool matching_child = false;
        for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY - 1; i++) {
            struct user_child_job *job = &child_jobs[i];
            if (job->state == USER_CHILD_UNUSED
                || job->parent_process_id != parent->id
                || (requested_process_id != -1
                    && job->process_id != (uint64_t)requested_process_id)) {
                continue;
            }
            matching_child = true;
            if (job->state == USER_CHILD_FINISHED) {
                finished = job;
                break;
            }
        }
        if (finished != NULL) {
            bool started = finished->started;
            uint64_t process_id = finished->process_id;
            uint64_t status = finished->exit_status;
            finished->state = USER_CHILD_UNUSED;
            if (wait_status != NULL
                && paging_user_range_valid((uintptr_t)wait_status,
                                           sizeof(*wait_status), true,
                                           false)) {
                *wait_status = (uint32_t)((status & 0xffu) << 8);
            }
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return started ? (int64_t)process_id : -5;
        }
        if (!matching_child) {
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return -10;
        }
        if (no_hang) {
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return 0;
        }
        if (!scheduler_block_current_locked(child_jobs)) {
            if ((flags & (1u << 9)) != 0) {
                __asm__ volatile ("sti" : : : "memory");
            }
            return -5;
        }
        if ((flags & (1u << 9)) != 0) {
            __asm__ volatile ("sti" : : : "memory");
        }
    }
}

static void user_orphan_children(uint64_t parent_process_id) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    for (size_t i = 0; i < SCHEDULER_TASK_CAPACITY - 1; i++) {
        if (child_jobs[i].parent_process_id != parent_process_id) {
            continue;
        }
        if (child_jobs[i].state == USER_CHILD_FINISHED) {
            child_jobs[i].state = USER_CHILD_UNUSED;
        } else if (child_jobs[i].state == USER_CHILD_RUNNING) {
            child_jobs[i].parent_process_id = 0;
        }
    }
    if ((flags & (1u << 9)) != 0) {
        __asm__ volatile ("sti" : : : "memory");
    }
}

bool user_process_self_test(void) {
    uint64_t fault_process_id;
    uint64_t fault_status;
    if (!user_process_run(USER_PROGRAM_FAULT_TEST, &fault_process_id,
                          &fault_status)
        || fault_status != 142) {
        return false;
    }

    uint64_t elf_process_id;
    uint64_t elf_status;
    bool started = user_process_run(USER_PROGRAM_MODULE_ELF, &elf_process_id,
                                    &elf_status);
    if (started && elf_status == 0) {
        console_write_string(
            "OPOS: kernel ELF segments; dynamic RELRO/COPY/IFUNC, versions, TLS, and lifecycle passed\n");
    } else if (started) {
        console_write_string("OPOS: process test exit status ");
        console_write_hex(elf_status);
        console_write_string("\n");
    }
    return started && elf_status == 0
        && elf_process_id == fault_process_id + 1;
}

struct concurrent_process_test_result {
    bool started;
    uint64_t process_id;
    uint64_t exit_status;
};

static struct concurrent_process_test_result concurrent_results[2];

static void concurrent_process_test_worker(void *argument) {
    struct concurrent_process_test_result *result = argument;
    result->started = user_process_run(USER_PROGRAM_PREEMPT_TEST,
                                       &result->process_id,
                                       &result->exit_status);
}

bool user_process_concurrent_self_test(void) {
    concurrent_results[0] = (struct concurrent_process_test_result) {0};
    concurrent_results[1] = (struct concurrent_process_test_result) {0};
    uint64_t first_task;
    uint64_t second_task;
    if (!scheduler_spawn(concurrent_process_test_worker, &concurrent_results[0],
                         &first_task)
        || !scheduler_spawn(concurrent_process_test_worker,
                            &concurrent_results[1], &second_task)) {
        return false;
    }

    while (!scheduler_task_finished(first_task)
           || !scheduler_task_finished(second_task)) {
        __asm__ volatile ("hlt" : : : "memory");
    }

    return concurrent_results[0].started && concurrent_results[1].started
        && concurrent_results[0].exit_status == 0
        && concurrent_results[1].exit_status == 0
        && concurrent_results[0].process_id != concurrent_results[1].process_id;
}

static volatile uint64_t input_wait_background_iterations;

static void input_wait_background_worker(void *argument) {
    (void)argument;
    uint64_t start = timer_ticks();
    while (timer_ticks() - start < 20) {
        input_wait_background_iterations++;
    }
}

bool user_process_input_wait_self_test(void) {
    input_wait_background_iterations = 0;
    uint64_t background_task;
    if (!scheduler_spawn(input_wait_background_worker, NULL,
                         &background_task)) {
        return false;
    }

    uint64_t process_id;
    uint64_t exit_status;
    bool process_started = user_process_run(USER_PROGRAM_INPUT_TEST,
                                             &process_id, &exit_status);
    bool background_completed_while_waiting =
        scheduler_task_finished(background_task);
    while (!scheduler_task_finished(background_task)) {
        __asm__ volatile ("hlt" : : : "memory");
    }
    return process_started && process_id != 0 && exit_status == 0
        && background_completed_while_waiting
        && input_wait_background_iterations != 0;
}
