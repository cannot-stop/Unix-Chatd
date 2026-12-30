/*
 * mode_prefork.c : 模式二 —— prefork 预派生模型
 *
 * 主进程创建监听套接字后，预先 fork 出 N 个 worker 子进程，
 * 所有子进程共享同一个监听 fd 各自 accept（用 EPOLLEXCLUSIVE 缓解惊群），
 * 每个子进程内部仍然是 epoll + 线程池 + 连接池。
 *
 * 主进程只做两件事：监视子进程是否退出（退出就补齐）、回收其遗留连接。
 *
 * 覆盖特性：
 *   [F03] 多进程   [F17] prefork 预派生子进程   [F16] epoll
 *   [F02] 多线程   [F06] 连接池  [F09] 线程池  [F15] sendfile  [F18] 多模块结合
 */
#include "common.h"
#include "room.h"
#include "epoll_core.h"
#include <sys/wait.h>

#define MAX_WORKERS 64

static volatile sig_atomic_t g_stop = 0;
static pid_t g_children[MAX_WORKERS];
static int   g_nchildren = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* ---------------- 子进程主体 ---------------- */
static void prefork_child_main(const server_opts_t *o, int lfd, room_t *room)
{
    epoll_ctx_t ctx;

    /* 子进程里重置停止标志，独立响应信号 */
    g_stop = 0;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    if (epoll_core_init(&ctx, room, lfd, "prefork-worker",
                        o->threads, o->pool, o->delay_ms, o->heartbeat, 1) < 0)
        _exit(2);

    LOGI(F_17, "prefork worker started: pid=%d shared listen fd=%d", (int)getpid(), lfd);

    epoll_core_run(&ctx, &g_stop);

    LOGI(F_17, "prefork worker exited: pid=%d", (int)getpid());
    epoll_core_destroy(&ctx);
    _exit(0);
}

static pid_t spawn_worker(const server_opts_t *o, int lfd, room_t *room)
{
    pid_t p = fork();

    if (p < 0) {
        LOGE(F_03, "fork failed: %s", strerror(errno));
        return -1;
    }
    if (p == 0)
        prefork_child_main(o, lfd, room);   /* 不返回 */
    return p;
}

int run_mode_prefork(const server_opts_t *o)
{
    room_t *room;
    int lfd, i, workers;

    workers = o->workers;
    if (workers <= 0)
        workers = 4;
    if (workers > MAX_WORKERS)
        workers = MAX_WORKERS;

    /* 共享内存与监听套接字必须在 fork 之前准备好 */
    room = room_create(o->maxclients, "prefork");
    if (!room)
        return 1;
    room_set_file_dir(room, o->filedir);
    lfd = create_listen_socket(o->ip, o->port, 511, 0);
    if (lfd < 0) {
        room_destroy(room);
        return 1;
    }

    LOGI(F_17, "prefork mode started: pre-forking %d workers sharing listen %s:%d",
         workers, o->ip ? o->ip : "0.0.0.0", o->port);
    LOGI(F_03, "master pid=%d only supervises children; chat room state lives in shared memory",
         (int)getpid());

    for (i = 0; i < workers; i++) {
        pid_t p = spawn_worker(o, lfd, room);
        if (p > 0) {
            g_children[g_nchildren++] = p;
            LOGI(F_17, "spawned worker #%d pid=%d", i + 1, (int)p);
        }
    }
    if (g_nchildren == 0) {
        LOGE(F_03, "no worker could be started");
        close(lfd);
        room_destroy(room);
        return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    /* 主进程监视循环 */
    while (!g_stop) {
        int st;
        pid_t p;

        for (;;) {
            int k, found = -1;

            p = waitpid(-1, &st, WNOHANG);
            if (p <= 0)
                break;
            for (k = 0; k < g_nchildren; k++) {
                if (g_children[k] == p) {
                    found = k;
                    break;
                }
            }
            if (WIFSIGNALED(st))
                LOGW(F_03, "worker pid=%d killed by signal %d", (int)p, WTERMSIG(st));
            else
                LOGW(F_03, "worker pid=%d exited, status=%d", (int)p, WEXITSTATUS(st));

            /* 该进程名下的连接要回收，否则共享内存里会残留僵尸连接 */
            room_reap_pid(room, (int)p);

            if (found >= 0) {
                if (g_stop) {
                    g_children[found] = 0;
                } else {
                    /* 自动补齐，保证 worker 数量恒定 */
                    pid_t np = spawn_worker(o, lfd, room);
                    if (np > 0) {
                        g_children[found] = np;
                        LOGI(F_17, "re-spawned child pid=%d to replace exited pid=%d",
                             (int)np, (int)p);
                    } else {
                        g_children[found] = 0;
                    }
                }
            }
        }

        LOGD(F_03, "master stats: online=%d total_msgs=%lld",
             room_online_count(room), room_msg_count(room));
        sleep(1);
    }

    /* 通知所有 worker 退出 */
    LOGI(F_03, "shutdown requested, terminating %d workers", g_nchildren);
    for (i = 0; i < g_nchildren; i++) {
        if (g_children[i] > 0)
            kill(g_children[i], SIGTERM);
    }
    for (i = 0; i < g_nchildren; i++) {
        if (g_children[i] > 0) {
            int st;
            waitpid(g_children[i], &st, 0);
        }
    }

    close(lfd);
    room_destroy(room);
    LOGI(F_17, "prefork mode exited");
    return 0;
}
