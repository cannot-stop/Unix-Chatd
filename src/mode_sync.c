/*
 * mode_sync.c : 模式四 —— 阻塞式同步网络（一连接一线程）
 *
 * 与 mode_thread 的 epoll 异步模型形成对比：
 *   这里的 socket 是阻塞的，read/write 都是同步调用，
 *   每个连接分配一个线程（[F02]），线程通过 poll 加 100ms 超时轮询，
 *   以便在没有新数据时也能把聊天室环形缓冲里的广播消息发出去。
 *
 * 覆盖特性：
 *   [F02] 多线程  [F04] 同步网络  [F06] 连接池  [F07] 互斥锁
 *   [F08] 条件变量 [F12] 延迟     [F15] sendfile  [F18] 多模块结合
 */
#include "common.h"
#include "room.h"
#include "conn_pool.h"
#include <sys/sendfile.h>
#include <poll.h>

static volatile sig_atomic_t g_stop = 0;

typedef struct {
    conn_t      *conn;
    conn_pool_t *pool;
    room_t      *room;
    int          delay_ms;
} sync_arg_t;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* 阻塞地把文件发完（同步模型） */
static void sync_send_file(room_t *room, conn_t *c)
{
    long long start = now_ms();
    unsigned long long total = 0;

    c->file_fd = open(c->file_path, O_RDONLY);
    if (c->file_fd < 0) {
        LOGE(F_15, "cannot open file: %s (%s)", c->file_path, strerror(errno));
        room_push_text(room, c->slot, "ERR server cannot open that file\n");
        return;
    }
    for (;;) {
        off_t off = (off_t)c->file_off;
        size_t remain = (size_t)(c->file_size - c->file_off);
        ssize_t n;

        if (remain == 0)
            break;
        n = sendfile(c->fd, c->file_fd, &off, remain);
        c->file_off = (long long)off;
        if (n > 0) {
            total += (unsigned long long)n;
            c->bytes_out += (unsigned long long)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        LOGE(F_15, "sendfile failed: %s", strerror(errno));
        break;
    }
    close(c->file_fd);
    c->file_fd = -1;
    c->pending_file = 0;

    {
        long long el = now_ms() - start;
        if (el <= 0)
            el = 1;
        LOGI(F_15, "file transfer done (sync mode): %s sent %llu bytes in %lldms (%.2f MB/s) method=sendfile() zero-copy",
             c->file_path, total, el,
             ((double)total / (1024.0 * 1024.0)) / ((double)el / 1000.0));
    }
}

/* 连接处理线程：阻塞 read/write + poll 超时轮询 */
static void *sync_conn_thread(void *argp)
{
    sync_arg_t *a = (sync_arg_t *)argp;
    conn_t *c = a->conn;
    room_t *room = a->room;
    int fd = c->fd;

    LOGD(F_02, "connection thread started: tid=%lu fd=%d slot=%d",
         (unsigned long)pthread_self(), fd, c->slot);

    for (;;) {
        struct pollfd pfd;
        int pr;

        if (g_stop || c->closing)
            break;

        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        pr = poll(&pfd, 1, 100);     /* 100ms 超时，便于定时刷出广播数据 */
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        if (pr > 0) {
            if (pfd.revents & (POLLERR | POLLNVAL)) {
                c->closing = 1;
                break;
            }
            if (pfd.revents & (POLLIN | POLLHUP)) {
                ssize_t n;
                size_t pos;

                if (c->inlen >= sizeof(c->inbuf) - 1) {
                    c->closing = 1;
                    break;
                }
                n = read(fd, c->inbuf + c->inlen, sizeof(c->inbuf) - 1 - c->inlen);
                if (n > 0) {
                    c->inlen += (size_t)n;
                    c->bytes_in += (unsigned long long)n;
                    c->last_active_ms = now_ms();
                } else if (n == 0) {
                    c->closing = 1;      /* 对端关闭 */
                    break;
                } else if (errno != EINTR && errno != EAGAIN) {
                    c->closing = 1;
                    break;
                }

                /* 按 '\n' 切出完整命令并同步处理 */
                pos = 0;
                while (pos < c->inlen) {
                    char *nl = (char *)memchr(c->inbuf + pos, '\n', c->inlen - pos);
                    size_t len;
                    char line[ROOM_LINE_MAX];
                    room_action_t act;

                    if (!nl)
                        break;
                    len = (size_t)(nl - (c->inbuf + pos));
                    if (len > sizeof(line) - 1)
                        len = sizeof(line) - 1;
                    memcpy(line, c->inbuf + pos, len);
                    line[len] = '\0';
                    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' '))
                        line[--len] = '\0';
                    pos = (size_t)(nl - c->inbuf) + 1;

                    if (line[0] == '\0')
                        continue;
                    if (a->delay_ms > 0)
                        usleep((useconds_t)a->delay_ms * 1000);   /* [F12] 模拟延迟 */

                    room_handle_line(room, c->slot, line, &act);
                    if (act.disconnect)
                        c->closing = 1;
                    if (act.has_file) {
                        c->pending_file = 1;
                        snprintf(c->file_path, sizeof(c->file_path), "%s", act.file_path);
                        c->file_size = act.file_size;
                        c->file_off = 0;
                        c->file_bytes = 0;
                    }
                }
                if (pos > 0) {
                    memmove(c->inbuf, c->inbuf + pos, c->inlen - pos);
                    c->inlen -= pos;
                }
            }
        }

        /* 把聊天室环形缓冲里的数据同步写出 */
        for (;;) {
            size_t n = room_drain(room, c->slot, c->outbuf, sizeof(c->outbuf));
            if (n == 0)
                break;
            if (write_all(fd, c->outbuf, n) != (ssize_t)n) {
                c->closing = 1;
                break;
            }
            c->bytes_out += (unsigned long long)n;
            c->last_active_ms = now_ms();
        }
        if (c->closing)
            break;

        /* 文件发送（同步阻塞方式 + sendfile 零拷贝） */
        if (c->pending_file)
            sync_send_file(room, c);
    }

    LOGD(F_02, "connection thread finished: fd=%d slot=%d", fd, c->slot);
    close(fd);
    room_free_client(room, c->slot);
    conn_pool_release(a->pool, c);
    free(a);
    return NULL;
}

int run_mode_sync(const server_opts_t *o)
{
    room_t *room;
    conn_pool_t pool;
    int lfd;
    pthread_attr_t attr;
    long long last_hb;
    int poll_ms;

    room = room_create(o->maxclients, "sync");
    if (!room)
        return 1;
    room_set_file_dir(room, o->filedir);
    if (conn_pool_init(&pool, o->pool) < 0) {
        room_destroy(room);
        return 1;
    }
    lfd = create_listen_socket(o->ip, o->port, 511, 0);
    if (lfd < 0) {
        conn_pool_destroy(&pool);
        room_destroy(room);
        return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    LOGI(F_04, "sync network server started: listening on %s:%d model=blocking accept + one thread per connection + blocking read/write",
         o->ip ? o->ip : "0.0.0.0", o->port);
    LOGI(F_02, "each new connection spawns one handler thread via pthread_create");
    if (o->heartbeat > 0)
        LOGI(F_12, "heartbeat enabled: pushed every %d ms", o->heartbeat);

    last_hb = now_ms();
    poll_ms = 500;
    if (o->heartbeat > 0 && o->heartbeat < poll_ms)
        poll_ms = o->heartbeat;

    while (!g_stop) {
        pthread_t tid;
        sync_arg_t *a;
        struct pollfd pfd;
        int pr, cfd, slot;
        conn_t *c;

        /* [F12] 心跳：由 accept 主循环统一推送（只推给本进程的在线连接） */
        if (o->heartbeat > 0 && now_ms() - last_hb >= o->heartbeat) {
            int sent = room_heartbeat(room, (int)getpid());
            last_hb = now_ms();
            LOGD(F_12, "heartbeat pushed to %d online connections", sent);
        }

        /* 用 poll 加超时，保证 Ctrl+C 能及时响应 */
        pfd.fd = lfd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        pr = poll(&pfd, 1, poll_ms);
        if (pr <= 0)
            continue;
        if (!(pfd.revents & POLLIN))
            continue;

        cfd = accept(lfd, NULL, NULL);        /* 阻塞式 accept */
        if (cfd < 0) {
            if (errno == EINTR)
                continue;
            LOGW(F_04, "accept failed: %s", strerror(errno));
            continue;
        }
        set_sock_opt_keepalive(cfd);

        slot = room_alloc_client(room, (int)getpid());
        if (slot < 0) {
            LOGW(F_18, "chat room is full, rejecting new connection");
            close(cfd);
            continue;
        }
        /* [F08] 池空时会用条件变量等待，直到有连接被归还 */
        c = conn_pool_acquire(&pool, -1);
        if (!c) {
            room_free_client(room, slot);
            close(cfd);
            continue;
        }
        conn_reset(c, cfd, slot);

        a = (sync_arg_t *)malloc(sizeof(*a));
        if (!a) {
            conn_pool_release(&pool, c);
            room_free_client(room, slot);
            close(cfd);
            continue;
        }
        a->conn = c;
        a->pool = &pool;
        a->room = room;
        a->delay_ms = o->delay_ms;

        if (pthread_create(&tid, &attr, sync_conn_thread, a) != 0) {
            LOGE(F_02, "pthread_create failed: %s", strerror(errno));
            conn_pool_release(&pool, c);
            room_free_client(room, slot);
            close(cfd);
            free(a);
            continue;
        }
        LOGD(F_02, "spawned handler thread for fd=%d (slot=%d)", cfd, slot);
    }

    pthread_attr_destroy(&attr);
    LOGI(F_03, "shutting down sync mode server");
    close(lfd);
    conn_pool_destroy(&pool);
    room_destroy(room);
    return 0;
}
