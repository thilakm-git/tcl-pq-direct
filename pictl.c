/*
 * pictl - set TCL (MediaTek "sita" middleware) picture values from a root shell
 *
 * The picture functions live in native code (libsitatv.so) reached over a
 * private MediaTek binder channel. The middleware only answers processes it
 * has signed off on, so a shell of your own gets nothing back. The TV's own
 * settings app (com.tcl.settings) is a trusted process and already has
 * libsitatv.so loaded, so this tool attaches to it with ptrace and calls the
 * picture functions from inside it, then detaches. The settings app keeps
 * running untouched.
 *
 * Function addresses are resolved at run time from the on-disk library's
 * dynamic symbol table, so a firmware update does not break the tool as long
 * as the function names stay the same.
 *
 * Build (ARM32, Android NDK):
 *   armv7a-linux-androideabi24-clang -O2 pictl.c -o pictl
 *
 * Use (run on the TV as root):
 *   pictl <pid of com.tcl.settings> SYM:arg0:arg1:... [SYM:...] ...
 * e.g.
 *   pictl 1234 tos_picture_set_mode:0:1:1:2 tos_picture_set_backlight:0:60:2
 *
 * Each SYM:... is one call. Up to four integer arguments, passed in r0..r3.
 * The function's return value (r0) is printed. Decimal or 0x-hex arguments.
 *
 * Only this one TV model and firmware has been tried. Argument meanings and
 * picture-mode numbers are specific to it; check them against your own set.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <elf.h>

#define LIBNAME "libsitatv.so"
#define LIBPATH "/system_ext/lib/" LIBNAME

/* ARM32 user register block as PTRACE_GETREGS returns it: 18 words. */
struct arm_regs { uint32_t uregs[18]; };
#define R_R0  0
#define R_LR  14
#define R_PC  15
#define R_CPSR 16
#define CPSR_T 0x20u   /* Thumb state bit */

/* Base address of the first libsitatv.so mapping in the target process. */
static uint32_t lib_base(pid_t pid) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/maps", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f) { perror("open maps"); return 0; }
    char line[512];
    uint32_t base = 0;
    while (fgets(line, sizeof line, f)) {
        if (strstr(line, LIBNAME)) {
            base = (uint32_t)strtoul(line, NULL, 16);
            break;
        }
    }
    fclose(f);
    if (!base) fprintf(stderr, "%s not mapped in pid %d\n", LIBNAME, (int)pid);
    return base;
}

/* File offset of a symbol in the on-disk library's .dynsym (ELF32). */
static uint32_t sym_offset(const char *name) {
    int fd = open(LIBPATH, O_RDONLY);
    if (fd < 0) { perror("open " LIBPATH); return 0; }

    Elf32_Ehdr eh;
    if (pread(fd, &eh, sizeof eh, 0) != (ssize_t)sizeof eh) { close(fd); return 0; }

    Elf32_Shdr *sh = calloc(eh.e_shnum, sizeof *sh);
    pread(fd, sh, (size_t)eh.e_shnum * sizeof *sh, eh.e_shoff);

    uint32_t found = 0;
    for (int i = 0; i < eh.e_shnum && !found; i++) {
        if (sh[i].sh_type != SHT_DYNSYM) continue;
        Elf32_Shdr *strh = &sh[sh[i].sh_link];
        char *strtab = malloc(strh->sh_size);
        pread(fd, strtab, strh->sh_size, strh->sh_offset);

        size_t n = sh[i].sh_size / sizeof(Elf32_Sym);
        Elf32_Sym *syms = malloc(sh[i].sh_size);
        pread(fd, syms, sh[i].sh_size, sh[i].sh_offset);

        for (size_t k = 0; k < n; k++) {
            if (syms[k].st_name && syms[k].st_value &&
                strcmp(strtab + syms[k].st_name, name) == 0) {
                found = syms[k].st_value;
                break;
            }
        }
        free(syms);
        free(strtab);
    }
    free(sh);
    close(fd);
    if (!found) fprintf(stderr, "symbol %s not found in %s\n", name, LIBPATH);
    return found;
}

/* Call func_addr(args...) inside the stopped target, return its r0. */
static int far_call(pid_t pid, uint32_t func_addr,
                    uint32_t *args, int nargs, uint32_t *ret) {
    struct arm_regs saved, regs;
    if (ptrace(PTRACE_GETREGS, pid, 0, &saved) < 0) { perror("GETREGS"); return -1; }
    regs = saved;

    for (int i = 0; i < nargs && i < 4; i++) regs.uregs[R_R0 + i] = args[i];
    regs.uregs[R_LR] = 0;                       /* return to 0 -> clean SIGSEGV */
    regs.uregs[R_PC] = func_addr & ~1u;
    if (func_addr & 1u) regs.uregs[R_CPSR] |= CPSR_T;   /* Thumb entry */
    else                regs.uregs[R_CPSR] &= ~CPSR_T;  /* ARM entry   */

    if (ptrace(PTRACE_SETREGS, pid, 0, &regs) < 0) { perror("SETREGS"); return -1; }
    if (ptrace(PTRACE_CONT, pid, 0, 0) < 0) { perror("CONT"); return -1; }

    int status;
    waitpid(pid, &status, 0);
    if (!WIFSTOPPED(status) || WSTOPSIG(status) != SIGSEGV) {
        fprintf(stderr, "unexpected stop (status 0x%x) calling 0x%x\n", status, func_addr);
        /* fall through: still restore registers below */
    }

    struct arm_regs after;
    ptrace(PTRACE_GETREGS, pid, 0, &after);
    if (ret) *ret = after.uregs[R_R0];

    /* Put the settings app back exactly as it was. */
    ptrace(PTRACE_SETREGS, pid, 0, &saved);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr,
            "usage: %s <pid> SYM:arg0:arg1:... [SYM:...] ...\n"
            "  e.g. %s 1234 tos_picture_set_mode:0:1:1:2 "
            "tos_picture_set_backlight:0:60:2\n", argv[0], argv[0]);
        return 2;
    }
    pid_t pid = (pid_t)atoi(argv[1]);

    uint32_t base = lib_base(pid);
    if (!base) return 1;

    if (ptrace(PTRACE_ATTACH, pid, 0, 0) < 0) { perror("ATTACH"); return 1; }
    int status; waitpid(pid, &status, 0);

    int rc = 0;
    for (int a = 2; a < argc; a++) {
        char spec[256];
        strncpy(spec, argv[a], sizeof spec - 1);
        spec[sizeof spec - 1] = 0;

        char *sym = strtok(spec, ":");
        if (!sym) { rc = 1; continue; }

        uint32_t args[4]; int n = 0;
        char *p;
        while ((p = strtok(NULL, ":")) && n < 4)
            args[n++] = (uint32_t)strtoul(p, NULL, 0);

        uint32_t off = sym_offset(sym);
        if (!off) { rc = 1; continue; }

        uint32_t r0 = 0;
        if (far_call(pid, base + off, args, n, &r0) == 0)
            printf("%s -> %u (0x%x)\n", sym, r0, r0);
        else
            rc = 1;
    }

    ptrace(PTRACE_DETACH, pid, 0, 0);
    return rc;
}
