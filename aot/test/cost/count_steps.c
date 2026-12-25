/* count_steps PROGRAM [ARGUMENTS]: how many instructions PROGRAM runs between its
 * system calls that name the files /call-cost/begin and /call-cost/end. Exact, and
 * the same on every machine that runs the same binary; needs neither perf nor
 * valgrind. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

static pid_t child;

static int names(unsigned long address, const char *path) {
    char text[32] = {0};
    if (address < 4096) return 0;
    for (size_t i = 0; i + sizeof(long) <= sizeof text; i += sizeof(long)) {
        errno = 0;
        long word = ptrace(PTRACE_PEEKDATA, child, address + i, 0);
        if (errno) break;
        memcpy(text + i, &word, sizeof word);
        if (memchr(&word, 0, sizeof word)) break;
    }
    return strncmp(text, path, sizeof text) == 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    child = fork();
    if (child == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        execv(argv[1], argv + 1);
        _exit(127);
    }
    int status, counting = 0, inside = 0;
    long steps = 0;
    unsigned long long last = 0;
    waitpid(child, &status, 0);
    if (!WIFSTOPPED(status)) { fprintf(stderr, "count_steps: ptrace isn't allowed here\n"); return 2; }
    ptrace(PTRACE_SETOPTIONS, child, 0, PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL);
    for (;;) {
        if (ptrace(counting ? PTRACE_SINGLESTEP : PTRACE_SYSCALL, child, 0, 0) < 0) { perror("count_steps: ptrace"); return 2; }
        waitpid(child, &status, 0);
        if (WIFEXITED(status) || WIFSIGNALED(status)) { fprintf(stderr, "count_steps: the program ended before its second mark\n"); return 2; }
        if (counting) {
            struct user_regs_struct r;
            if (ptrace(PTRACE_GETREGS, child, 0, &r) < 0) return 2;
            steps += r.rip != last;     /* `rep movsb` stops after each byte */
            last = r.rip;
            /* 0F 05 is `syscall`: look at its path before it runs. */
            errno = 0;
            long code = ptrace(PTRACE_PEEKTEXT, child, r.rip, 0);
            if ((code & 0xffff) == 0x050f && (names(r.rdi, "/call-cost/end") || names(r.rsi, "/call-cost/end"))) break;
        } else if (WSTOPSIG(status) == (SIGTRAP | 0x80)) {
            struct user_regs_struct r;
            inside = !inside;
            ptrace(PTRACE_GETREGS, child, 0, &r);
            if (!inside && (names(r.rdi, "/call-cost/begin") || names(r.rsi, "/call-cost/begin"))) counting = 1;
        }
    }
    printf("%ld\n", steps);
    return 0;
}
