/*
 * mode_thread.c : 模式一 —— 单进程 + epoll + 线程池（异步网络）
 *
 * 覆盖特性：
 *   [F02] 多线程   [F05] 异步网络   [F06] 连接池
 *   [F07] 互斥锁   [F08] 条件变量   [F09] 线程池
 *   [F12] 心跳/延迟 [F15] sendfile   [F16] epoll   [F18] 多模块结合
 */
#include "common.h"
#include "room.h"
#include "epoll_core.h"

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

int run_mode_thread(const server_opts_t *o)
{
    room_t *room;
    epoll_ctx_t ctx;
    int lfd;

    room = room_create(o->maxclients, "thread");
    if (!room)
        return 1;
    room_set_file_dir(room, o->filedir);

    lfd = create_listen_socket(o->ip, o->port, 511, 0);
    if (lfd < 0) {
        room_destroy(room);
        return 1;
    }

    if (epoll_core_init(&ctx, room, lfd, "thread-epoll",
                        o->threads, o->pool, o->delay_ms, o->heartbeat, 0) < 0) {
        close(lfd);
        room_destroy(room);
        return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    LOGI(F_01, "server started: listening on %s:%d (Ctrl+C to stop)",
         o->ip ? o->ip : "0.0.0.0", o->port);

    epoll_core_run(&ctx, &g_stop);

    LOGI(F_03, "shutting down: cleaning up pools and shared memory");
    epoll_core_destroy(&ctx);
    close(lfd);
    room_destroy(room);
    return 0;
}
