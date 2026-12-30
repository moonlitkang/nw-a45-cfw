#ifndef A40_QSG_GUARD_H
#define A40_QSG_GUARD_H

#include <stdint.h>
#include <sys/types.h>

#define QSG_MAX_TARGETS 8

typedef void (*QsgPanCallback)(void *ctx, uint32_t yoffset);
typedef void (*QsgLogFn)(const char *fmt, ...);

typedef struct {
    pid_t tid;
    int skip_pan;
    uint32_t pending_yoff;
} QsgTarget;

typedef struct {
    pid_t hpid;
    QsgTarget targets[QSG_MAX_TARGETS];
    int n_targets;
    uint32_t intercepted_count;
    QsgLogFn log_fn;
} QsgGuard;

int qsg_guard_attach(QsgGuard *g, QsgLogFn log_fn);
int qsg_guard_poll(QsgGuard *g, QsgPanCallback on_pan, void *cb_ctx);
void qsg_guard_detach(QsgGuard *g);
int qsg_guard_is_active(const QsgGuard *g);

#endif /* A40_QSG_GUARD_H */
