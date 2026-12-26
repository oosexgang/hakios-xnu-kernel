/*
 * Darwin GSI: the kernel's system calls to the Linux it runs on. Every one of them goes through
 * gsi_linux_syscall() (gsi_gate.s), whose few instructions are the only ones in a process of the system that a
 * seccomp filter lets make a system call: everything else that does, Darwin's code, traps into the kernel.
 */
#ifndef _GSI_LINUX_H_
#define _GSI_LINUX_H_

#include <stdint.h>

/* arm64's numbers (include/uapi/asm-generic/unistd.h) */
#define LNX_epoll_create1       20
#define LNX_epoll_ctl           21
#define LNX_epoll_pwait         22
#define LNX_ioctl               29
#define LNX_openat              56
#define LNX_close               57
#define LNX_lseek               62
#define LNX_read                63
#define LNX_ppoll               73
#define LNX_write               64
#define LNX_pread64             67
#define LNX_pwrite64            68
#define LNX_fstat               80
#define LNX_exit                93
#define LNX_exit_group          94
#define LNX_futex               98
#define LNX_nanosleep           101
#define LNX_timer_create        107
#define LNX_timer_settime       110
#define LNX_clock_settime       112
#define LNX_clock_gettime       113
#define LNX_clock_nanosleep     115
#define LNX_sched_setaffinity   122
#define LNX_sched_yield         124
#define LNX_kill                129
#define LNX_tgkill              131
#define LNX_sigaltstack         132
#define LNX_rt_sigaction        134
#define LNX_rt_sigprocmask      135
#define LNX_rt_sigreturn        139
#define LNX_prctl               167
#define LNX_getpid              172
#define LNX_gettid              178
#define LNX_sendto              206
#define LNX_recvfrom            207
#define LNX_munmap              215
#define LNX_mremap              216
#define LNX_clone               220
#define LNX_execve              221
#define LNX_mmap                222
#define LNX_mprotect            226
#define LNX_madvise             233
#define LNX_wait4               260
#define LNX_seccomp             277
#define LNX_memfd_create        279

#define LNX_PROT_NONE           0
#define LNX_PROT_READ           1
#define LNX_PROT_WRITE          2
#define LNX_PROT_EXEC           4
#define LNX_MAP_SHARED          0x01
#define LNX_MAP_PRIVATE         0x02
#define LNX_MAP_FIXED           0x10
#define LNX_MAP_ANONYMOUS       0x20
#define LNX_MAP_NORESERVE       0x4000
#define LNX_MAP_FIXED_NOREPLACE 0x100000

#define LNX_FUTEX_WAIT          0
#define LNX_FUTEX_WAKE          1
#define LNX_FUTEX_PRIVATE       128

#define LNX_CLOCK_REALTIME      0
#define LNX_CLOCK_MONOTONIC     1

#define LNX_EINTR               4
#define LNX_EAGAIN              11

struct lnx_timespec {
	int64_t tv_sec, tv_nsec;
};

long gsi_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);

#define gsi_sys0(n)                     gsi_linux_syscall((n), 0, 0, 0, 0, 0, 0)
#define gsi_sys1(n, a)                  gsi_linux_syscall((n), (long)(a), 0, 0, 0, 0, 0)
#define gsi_sys2(n, a, b)               gsi_linux_syscall((n), (long)(a), (long)(b), 0, 0, 0, 0)
#define gsi_sys3(n, a, b, c)            gsi_linux_syscall((n), (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define gsi_sys4(n, a, b, c, d)         gsi_linux_syscall((n), (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define gsi_sys5(n, a, b, c, d, e)      gsi_linux_syscall((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), 0)
#define gsi_sys6(n, a, b, c, d, e, f)   gsi_linux_syscall((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

/* the console, before the kernel has one: straight to the launcher's log */
void gsi_early_puts(const char *s);
void gsi_early_hex(const char *what, uint64_t v);
__attribute__((noreturn)) void gsi_die(const char *why);

#endif /* _GSI_LINUX_H_ */
