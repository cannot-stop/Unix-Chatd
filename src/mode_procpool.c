/*
 * mode_procpool.c : 模式三 —— 进程池 + 连接描述符传递
 *
 * 与 prefork 的区别：
 *   prefork 是"子进程自己去 accept"；
 *   进程池是"主进程统一 accept"，再把已连接 fd 通过 UNIX 域套接字的
 *   SCM_RIGHTS 辅助数据（sendmsg/recvmsg）派发给空闲的 worker 进程。
 *   这样主进程能做集中调度（轮询/负载统计），worker 只负责服务。
 *
 * 覆盖特性：
 *   [F03] 多进程  [F10] 进程池  [F16] epoll  [F02] 多线程
 *   [F06] 连接池  [F09] 线程池  [F15] sendfile  [F18] 多模块结合
 */
#include "common.h"
#include "room.h"
#include "epoll_core.h"
#include <sys/wait.h>
#include <poll.h>

#define MAX_WORKERS 64

typedef struct {
    pid_t pid;
    int   ctrl;                 /* 主进程这一端的控制套接字 */
    unsigned long long dispatched;
    int   alive;
} worker_t;

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* ---------------- worker 进程 ---------------- */

/* master 传来一个新连接 fd 时的回调 */
static void worker_on_ctrl(epoll_ctx_t *ctx)
{
    for (;;) {
        int fd = recv_fd(ctx->ctrl_fd);
        if (fd < 0)
            break;              /* EAGAIN：这一批已经取完 */
        LOGI(F_10, "worker pid=%d received connection fd=%d from master", (int)getpid(), fd);
        if (epoll_core_adopt(ctx, fd) < 0) {
            LOGE(F_10, "worker failed to adopt fd=%d", fd);
            close(fd);
        }
    }
}

static void procpool_worker_main(const server_opts_t *o, int ctrl, room_t *room)
{
    epoll_ctx_t ctx;

    g_stop = 0;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    /* worker 不持有监听 fd，只处理 master 派发来的连接 */
    if (epoll_core_init(&ctx, room, -1, "procpool-worker",
                        o->threads, o->pool, o->delay_ms, o->heartbeat, 0) < 0)
        _exit(2);
    if (epoll_core_add_ctrl(&ctx, ctrl, worker_on_ctrl) < 0)
        _exit(3);

    LOGI(F_10, "process pool worker ready: pid=%d (waiting for master to dispatch connections)", (int)getpid());

    epoll_core_run(&ctx, &g_stop);

    epoll_core_destroy(&ctx);
    close(ctrl);
    LOGI(F_10, "process pool worker exited: pid=%d", (int)getpid());
    _exit(0);
}

/* ---------------- 主进程 ---------------- */

static int spawn_worker(worker_t *w, const server_opts_t *o, room_t *room, int lfd)
{
    int sv[2];
    pid_t p;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        LOGE(F_10, "socketpair failed: %s", strerror(errno));
        return -1;
    }
    p = fork();
    if (p < 0) {
        LOGE(F_03, "fork failed: %s", strerror(errno));
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
    if (p == 0) {
        close(sv[0]);                       /* 子进程只用 sv[1] */
        if (lfd >= 0)
            close(lfd);                     /* worker 不 accept，关掉继承来的监听 fd */
        procpool_worker_main(o, sv[1], room);
    }
    close(sv[1]);
    set_nonblocking(sv[0]);                 /* master 端非阻塞，便于 poll */
    w->pid = p;
    w->ctrl = sv[0];
    w->dispatched = 0;
    w->alive = 1;
    return 0;
}

int run_mode_procpool(const server_opts_t *o)
{
    room_t *room;
    int lfd, i, nworkers, rr = 0;
    worker_t workers[MAX_WORKERS];

    nworkers = o->workers;
    if (nworkers <= 0)
        nworkers = 4;
    if (nworkers > MAX_WORKERS)
        nworkers = MAX_WORKERS;

    memset(workers, 0, sizeof(workers));
    for (i = 0; i < MAX_WORKERS; i++) {
        workers[i].ctrl = -1;
        workers[i].pid = -1;
    }

    room = room_create(o->maxclients, "procpool");
    if (!room)
        return 1;
    room_set_file_dir(room, o->filedir);
    lfd = create_listen_socket(o->ip, o->port, 511, 0);
    if (lfd < 0) {
        room_destroy(room);
        return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    LOGI(F_10, "process pool started: pre-creating %d workers, master accepts on %s:%d",
         nworkers, o->ip ? o->ip : "0.0.0.0", o->port);
    LOGI(F_03, "multiprocess model: master pid=%d accepts and dispatches; chat room state lives in shared memory",
         (int)getpid());

    for (i = 0; i < nworkers; i++) {
        if (spawn_worker(&workers[i], o, room, lfd) == 0)
            LOGI(F_10, "process pool worker #%d pid=%d ready (control socket fd=%d)",
                 i + 1, (int)workers[i].pid, workers[i].ctrl);
    }

    while (!g_stop) {
        struct pollfd pfd;
        int pr, cfd, pick = -1, try;

        /* 每一轮先回收挂掉的 worker */
        for (;;) {
            int st;
            pid_t p = waitpid(-1, &st, WNOHANG);
            if (p <= 0)
                break;
            for (i = 0; i < nworkers; i++) {
                if (workers[i].alive && workers[i].pid == p) {
                    LOGW(F_03, "worker pid=%d exited, respawning (had dispatched %llu connections)",
                         (int)p, workers[i].dispatched);
                    room_reap_pid(room, (int)p);
                    if (workers[i].ctrl >= 0)
                        close(workers[i].ctrl);
                    workers[i].ctrl = -1;
                    workers[i].alive = 0;
                    if (!g_stop)
                        spawn_worker(&workers[i], o, room, lfd);
                    break;
                }
            }
        }

        pfd.fd = lfd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        pr = poll(&pfd, 1, 500);
        if (pr <= 0 || !(pfd.revents & POLLIN)) {
            LOGD(F_10, "master stats: online=%d msgs=%lld",
                 room_online_count(room), room_msg_count(room));
            continue;
        }

        cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR)
                continue;
            LOGW(F_10, "accept failed: %s", strerror(errno));
            continue;
        }
        set_sock_opt_keepalive(cfd);

        /* 轮询挑一个活着的 worker，派发失败就换下一个 */
        for (try = 0; try < nworkers; try++) {
            pick = (rr + try) % nworkers;
            if (workers[pick].alive && workers[pick].ctrl >= 0) {
                if (send_fd(workers[pick].ctrl, cfd) == 0)
                    break;
                LOGW(F_10, "dispatch to worker pid=%d failed, trying next worker", (int)workers[pick].pid);
                pick = -1;
            }
        }
        if (pick >= 0 && try < nworkers) {
            workers[pick].dispatched++;
            rr = (pick + 1) % nworkers;
            LOGI(F_10, "connection fd=%d dispatched to worker pid=%d via SCM_RIGHTS (worker total %llu)",
                 cfd, (int)workers[pick].pid, workers[pick].dispatched);
        } else {
            LOGE(F_10, "no worker available, closing connection fd=%d", cfd);
        }
        close(cfd);     /* fd 已经通过 SCM_RIGHTS 复制到 worker，主进程这份可以关掉 */
    }

    LOGI(F_03, "shutdown requested, terminating %d workers", nworkers);
    for (i = 0; i < nworkers; i++) {
        if (workers[i].alive && workers[i].pid > 0)
            kill(workers[i].pid, SIGTERM);
    }
    for (i = 0; i < nworkers; i++) {
        if (workers[i].pid > 0) {
            int st;
            waitpid(workers[i].pid, &st, 0);
        }
        if (workers[i].ctrl >= 0)
            close(workers[i].ctrl);
    }

    close(lfd);
    room_destroy(room);
    LOGI(F_10, "process pool exited");
    return 0;
}
