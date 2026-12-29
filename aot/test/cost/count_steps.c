/* count_steps PROGRAM [ARGUMENTS]: how many instructions of its own PROGRAM runs
 * between its system calls that name the files /call-cost/begin and /call-cost/end.
 * Shared libraries don't count: calloc takes a third of the instructions in glibc
 * 2.41 that it took in 2.39, and memcpy depends on the CPU. So the count is the same
 * on every machine that runs the same binary, except for a few dozen instructions
 * that depend on addresses. Needs neither perf nor valgrind. */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <limits.h>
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

/* Where the kernel has put the program's own code: the mapping with its entry point. */
static int own_code(unsigned long long *from, unsigned long long *to) {
    char name[64], line[PATH_MAX + 128];
    unsigned long long pair[2], entry = 0;
    int found = 0;
    snprintf(name, sizeof name, "/proc/%d/auxv", (int)child);
    FILE *file = fopen(name, "r");
    while (file && fread(pair, sizeof pair, 1, file) == 1)
        if (pair[0] == AT_ENTRY) entry = pair[1];
    if (file) fclose(file);
    snprintf(name, sizeof name, "/proc/%d/maps", (int)child);
    file = fopen(name, "r");
    while (file && !found && fgets(line, sizeof line, file))
        found = sscanf(line, "%llx-%llx", from, to) == 2 && *from <= entry && entry < *to;
    if (file) fclose(file);
    return found;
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
    unsigned long long last = 0, from, to;
    waitpid(child, &status, 0);
    if (!WIFSTOPPED(status)) { fprintf(stderr, "count_steps: ptrace isn't allowed here\n"); return 2; }
    ptrace(PTRACE_SETOPTIONS, child, 0, PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL);
    if (!own_code(&from, &to)) { fprintf(stderr, "count_steps: the program's code isn't in /proc\n"); return 2; }
    for (;;) {
        if (ptrace(counting ? PTRACE_SINGLESTEP : PTRACE_SYSCALL, child, 0, 0) < 0) { perror("count_steps: ptrace"); return 2; }
        waitpid(child, &status, 0);
        if (WIFEXITED(status) || WIFSIGNALED(status)) { fprintf(stderr, "count_steps: the program ended before its second mark\n"); return 2; }
        if (counting) {
            struct user_regs_struct r;
            if (ptrace(PTRACE_GETREGS, child, 0, &r) < 0) return 2;
            if (r.rip >= from && r.rip < to) steps += r.rip != last;    /* `rep movsb` stops after each byte */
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
