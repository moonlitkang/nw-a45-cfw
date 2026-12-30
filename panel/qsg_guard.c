#define _GNU_SOURCE
#include "qsg_guard.h"

#include <dirent.h>
#include <errno.h>
#include <linux/fb.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __arm__
#ifndef PTRACE_SET_SYSCALL
#define PTRACE_SET_SYSCALL 23
#endif
#endif

static void sigchld_nop(int sig) {
    (void)sig;
}

static void trim_ws_local(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' ||
                       s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
}

static int is_digits_local(const char *s) {
    if (!s || !*s) return 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return 0;
    }
    return 1;
}

static int find_guard_targets(pid_t *out_hpid, pid_t tids_out[QSG_MAX_TARGETS]) {
    DIR *pd = opendir("/proc");
    struct dirent *de;
    int count = 0;
    *out_hpid = -1;
    if (!pd) return 0;

    while ((de = readdir(pd)) != NULL) {
        char path[128], buf[256];
        FILE *fp;
        int match = 0;
        long pid;
        if (!is_digits_local(de->d_name)) continue;
        pid = strtol(de->d_name, NULL, 10);
        if (pid <= 1) continue;
        snprintf(path, sizeof(path), "/proc/%ld/comm", pid);
        fp = fopen(path, "r");
        if (fp) {
            if (fgets(buf, sizeof(buf), fp)) {
                trim_ws_local(buf);
                if (strcmp(buf, "HgrmMediaPlayer") == 0) match = 1;
            }
            fclose(fp);
        }
        if (!match) continue;

        *out_hpid = (pid_t)pid;
        snprintf(path, sizeof(path), "/proc/%ld/task", pid);
        DIR *td = opendir(path);
        struct dirent *te;
        if (!td) break;
        while ((te = readdir(td)) != NULL && count < QSG_MAX_TARGETS) {
            char tc[160], tw[160], tb[64], wb[128];
            long tid;
            int select_tid = 0;
            if (!is_digits_local(te->d_name)) continue;
            tid = strtol(te->d_name, NULL, 10);
            if (tid <= 1 || tid == pid) continue;

            tb[0] = '\0';
            wb[0] = '\0';
            snprintf(tc, sizeof(tc), "%s/%ld/comm", path, tid);
            fp = fopen(tc, "r");
            if (fp) {
                if (fgets(tb, sizeof(tb), fp)) trim_ws_local(tb);
                fclose(fp);
            }
            snprintf(tw, sizeof(tw), "%s/%ld/wchan", path, tid);
            fp = fopen(tw, "r");
            if (fp) {
                if (fgets(wb, sizeof(wb), fp)) trim_ws_local(wb);
                fclose(fp);
            }

            if (strcmp(tb, "QSGRenderThread") == 0) {
                select_tid = 1;
            } else if (strcmp(tb, "HgrmMediaPlayer") == 0 &&
                       strncmp(wb, "do_sigtimedwait", 15) != 0) {
                /* Mali EGL swap worker threads share process comm "HgrmMediaPlayer" */
                select_tid = 1;
            }

            if (select_tid) {
                tids_out[count++] = (pid_t)tid;
            }
        }
        closedir(td);
        break;
    }
    closedir(pd);
    return count;
}

static int attach_one_target(QsgTarget *t, pid_t tid, QsgLogFn log_fn) {
    int st = 0;
    if (ptrace(PTRACE_ATTACH, tid, NULL, NULL) != 0) {
        if (log_fn) log_fn("PTRACE_ATTACH tid=%ld failed (%s)", (long)tid, strerror(errno));
        return -1;
    }
    for (int i = 0; i < 40; i++) {
        pid_t w = waitpid(tid, &st, __WALL | WNOHANG);
        if (w == tid && WIFSTOPPED(st)) {
            if (ptrace(PTRACE_SETOPTIONS, tid, 0, (void *)(uintptr_t)PTRACE_O_TRACESYSGOOD) != 0) {
                if (log_fn) log_fn("PTRACE_SETOPTIONS tid=%ld failed (%s)", (long)tid, strerror(errno));
                ptrace(PTRACE_DETACH, tid, 0, (void *)0);
                return -1;
            }
            if (ptrace(PTRACE_SYSCALL, tid, 0, (void *)0) != 0) {
                if (log_fn) log_fn("PTRACE_SYSCALL tid=%ld failed (%s)", (long)tid, strerror(errno));
                ptrace(PTRACE_DETACH, tid, 0, (void *)0);
                return -1;
            }
            t->tid = tid;
            t->skip_pan = 0;
            t->pending_yoff = 0;
            return 0;
        }
        if (w == tid && (WIFEXITED(st) || WIFSIGNALED(st))) {
            return -1;
        }
        usleep(10000);
    }
    ptrace(PTRACE_DETACH, tid, 0, (void *)0);
    return -1;
}

int qsg_guard_attach(QsgGuard *g, QsgLogFn log_fn) {
    pid_t hpid = -1;
    pid_t cand[QSG_MAX_TARGETS];
    struct sigaction sa;
    int n_cand;
    char tid_list[128] = "";
    size_t pos = 0;

    if (!g) return -1;
    memset(g, 0, sizeof(*g));
    g->hpid = -1;
    g->log_fn = log_fn;
    for (int i = 0; i < QSG_MAX_TARGETS; i++) g->targets[i].tid = -1;

    n_cand = find_guard_targets(&hpid, cand);
    if (hpid <= 0 || n_cand <= 0) {
        if (g->log_fn) g->log_fn("QSG/Mali render threads not found (proceeding without syscall guard)");
        return -1;
    }

    /* No SA_RESTART so poll() wakes via EINTR immediately when any tracee stops */
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigchld_nop;
    sa.sa_flags = 0;
    sigaction(SIGCHLD, &sa, NULL);

    g->hpid = hpid;
    for (int i = 0; i < n_cand; i++) {
        if (attach_one_target(&g->targets[g->n_targets], cand[i], log_fn) == 0) {
            int n = snprintf(tid_list + pos, sizeof(tid_list) - pos,
                             "%s%ld", pos ? "," : "", (long)cand[i]);
            if (n > 0 && pos + (size_t)n < sizeof(tid_list)) pos += (size_t)n;
            g->n_targets++;
        }
    }

    if (g->n_targets <= 0) {
        return -1;
    }
    if (g->log_fn) {
        g->log_fn("QSG syscall-guard active (hpid=%ld tids=%s)", (long)hpid, tid_list);
    }
    return 0;
}

int qsg_guard_is_active(const QsgGuard *g) {
    if (!g) return 0;
    for (int i = 0; i < g->n_targets; i++) {
        if (g->targets[i].tid > 0) return 1;
    }
    return 0;
}

int qsg_guard_poll(QsgGuard *g, QsgPanCallback on_pan, void *cb_ctx) {
    int intercepted = 0;
    if (!g || g->n_targets <= 0) return 0;

    for (int i = 0; i < g->n_targets; i++) {
        QsgTarget *t = &g->targets[i];
        if (t->tid <= 0) continue;

        for (;;) {
            int st = 0;
            pid_t w = waitpid(t->tid, &st, __WALL | WNOHANG);
            if (w == 0) break;
            if (w < 0) {
                if (errno == EINTR) continue;
                if (errno == ECHILD) t->tid = -1;
                break;
            }
            if (WIFEXITED(st) || WIFSIGNALED(st)) {
                t->tid = -1;
                break;
            }
            if (!WIFSTOPPED(st)) continue;

            int sig = WSTOPSIG(st);
            if (sig == (SIGTRAP | 0x80)) {
#ifdef __arm__
                struct user_regs regs;
                if (ptrace(PTRACE_GETREGS, t->tid, 0, &regs) == 0) {
                    if (t->skip_pan) {
                        regs.uregs[0] = 0;
                        ptrace(PTRACE_SETREGS, t->tid, 0, &regs);
                        t->skip_pan = 0;
                        g->intercepted_count++;
                        intercepted = 1;
                        if (on_pan) on_pan(cb_ctx, t->pending_yoff);
                    } else if (regs.uregs[7] == (unsigned long)__NR_ioctl &&
                               (regs.uregs[1] == (unsigned long)FBIOPAN_DISPLAY ||
                                regs.uregs[1] == (unsigned long)FBIOPUT_VSCREENINFO) &&
                               regs.uregs[0] >= 3u && regs.uregs[0] < 256u &&
                               regs.uregs[2] >= 0x10000u) {
                        uintptr_t yaddr = (uintptr_t)regs.uregs[2] +
                                          offsetof(struct fb_var_screeninfo, yoffset);
                        errno = 0;
                        long yv = ptrace(PTRACE_PEEKDATA, t->tid, (void *)yaddr, 0);
                        uint32_t yoff = (errno == 0) ? (uint32_t)yv : 0u;
                        if (ptrace(PTRACE_SET_SYSCALL, t->tid, 0, (void *)(uintptr_t)__NR_getpid) == 0) {
                            t->skip_pan = 1;
                            t->pending_yoff = yoff;
                        }
                    }
                }
#else
                (void)on_pan;
                (void)cb_ctx;
#endif
                ptrace(PTRACE_SYSCALL, t->tid, 0, (void *)0);
            } else {
                uintptr_t fwd = (sig == SIGSTOP || sig == SIGTRAP) ? 0u : (uintptr_t)sig;
                ptrace(PTRACE_SYSCALL, t->tid, 0, (void *)fwd);
            }
        }
    }
    return intercepted;
}

void qsg_guard_detach(QsgGuard *g) {
    int detached = 0;
    if (!g || g->n_targets <= 0) return;

    qsg_guard_poll(g, NULL, NULL);

    for (int i = 0; i < g->n_targets; i++) {
        QsgTarget *t = &g->targets[i];
        if (t->tid <= 0) continue;

        syscall(__NR_tgkill, g->hpid, t->tid, SIGSTOP);
        for (int k = 0; k < 250; k++) {
            int st = 0;
            pid_t w = waitpid(t->tid, &st, __WALL | WNOHANG);
            if (w == t->tid) {
                if (WIFEXITED(st) || WIFSIGNALED(st)) {
                    t->tid = -1;
                    break;
                }
                if (WIFSTOPPED(st)) {
                    int sig = WSTOPSIG(st);
                    if (sig == SIGSTOP) {
                        break;
                    }
                    if (sig == (SIGTRAP | 0x80)) {
#ifdef __arm__
                        if (t->skip_pan) {
                            struct user_regs regs;
                            if (ptrace(PTRACE_GETREGS, t->tid, 0, &regs) == 0) {
                                regs.uregs[0] = 0;
                                ptrace(PTRACE_SETREGS, t->tid, 0, &regs);
                            }
                            t->skip_pan = 0;
                        }
#endif
                        ptrace(PTRACE_SYSCALL, t->tid, 0, (void *)0);
                        continue;
                    } else {
                        uintptr_t fwd = (sig == SIGTRAP) ? 0u : (uintptr_t)sig;
                        ptrace(PTRACE_SYSCALL, t->tid, 0, (void *)fwd);
                        continue;
                    }
                }
            }
            usleep(2000);
        }

        if (t->tid > 0) {
            ptrace(PTRACE_DETACH, t->tid, 0, (void *)0);
            t->tid = -1;
            detached++;
        }
    }

    if (g->log_fn) {
        g->log_fn("QSG syscall-guard detached (count=%d intercepted_pans=%u)",
                  detached, (unsigned)g->intercepted_count);
    }
    g->n_targets = 0;
}
