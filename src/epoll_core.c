/*
 * epoll_core.c : 异步 I/O 核心
 *
 * 事件循环（I/O 线程）：
 *   1. epoll_wait 等待事件（200ms 超时用于心跳与定时刷出）
 *   2. 监听 fd 可读 -> accept4 取新连接 -> 连接池借 conn -> 加入 epoll
 *   3. 客户端可读   -> 非阻塞 read 到 inbuf -> 按 '\n' 切出完整命令 -> 交给线程池
 *   4. 线程池处理   -> 业务结果写入共享内存的"出站环形缓冲" -> eventfd 唤醒 I/O 线程
 *   5. I/O 线程刷出 -> room_drain 取出数据 write 到 socket；文件用 sendfile 零拷贝
 *
 * 只有 I/O 线程会碰 socket，工作线程只做业务计算，因此不存在并发读写同一个 fd 的竞态。
 */
#include "epoll_core.h"
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/sendfile.h>

#define TAG_LISTEN ((void *)(intptr_t)1)
#define TAG_WAKE   ((void *)(intptr_t)2)
#define TAG_CTRL   ((void *)(intptr_t)3)

#define COPY_CHUNK (64 * 1024)

typedef struct {
    epoll_ctx_t *ctx;
    conn_t      *conn;
    char         line[ROOM_LINE_MAX];
} cmd_task_t;

static void core_flush_conn(epoll_ctx_t *ctx, conn_t *c);
static void core_close_conn(epoll_ctx_t *ctx, conn_t *c);

/* ------------------------------------------------------------------ */
void epoll_core_wake(epoll_ctx_t *ctx)
{
    uint64_t one = 1;
    if (ctx && ctx->wake_fd >= 0) {
        ssize_t r = write(ctx->wake_fd, &one, sizeof(one));
        (void)r;
    }
}

/* ------------------------------------------------------------------ */
int epoll_core_init(epoll_ctx_t *ctx, room_t *room, int listen_fd, const char *mode,
                    int threads, int pool_capacity, int delay_ms, int heartbeat_ms,
                    int exclusive)
{
    struct epoll_event ev;

    memset(ctx, 0, sizeof(*ctx));
    ctx->room = room;
    ctx->listen_fd = listen_fd;
    ctx->threads = threads;
    ctx->delay_ms = delay_ms;
    ctx->heartbeat_ms = heartbeat_ms;
    ctx->exclusive = exclusive;
    ctx->mode_name = mode;
    ctx->ctrl_fd = -1;
    ctx->wake_fd = -1;

    /* [F16] 创建 epoll 实例 */
    ctx->epfd = epoll_create1(EPOLL_CLOEXEC);
    if (ctx->epfd < 0) {
        LOGE(F_16, "epoll_create1 failed: %s", strerror(errno));
        return -1;
    }

    /* 唤醒管道：工作线程 -> I/O 线程 */
    ctx->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (ctx->wake_fd < 0) {
        LOGE(F_16, "eventfd failed: %s", strerror(errno));
        return -1;
    }
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.ptr = TAG_WAKE;
    epoll_ctl(ctx->epfd, EPOLL_CTL_ADD, ctx->wake_fd, &ev);

    /* [F06] 连接池 */
    if (conn_pool_init(&ctx->cpool, pool_capacity) < 0)
        return -1;

    /* [F09] 线程池 */
    if (threads > 0) {
        if (thread_pool_init(&ctx->tpool, threads) < 0)
            return -1;
        ctx->use_tpool = 1;
    }

    /* 监听 fd */
    if (listen_fd >= 0) {
        set_nonblocking(listen_fd);
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
#ifdef EPOLLEXCLUSIVE
        if (exclusive)
            ev.events |= EPOLLEXCLUSIVE;   /* [F17] prefork：避免惊群 */
#endif
        ev.data.ptr = TAG_LISTEN;
        if (epoll_ctl(ctx->epfd, EPOLL_CTL_ADD, listen_fd, &ev) < 0) {
            LOGE(F_16, "epoll_ctl ADD listen fd failed: %s", strerror(errno));
            return -1;
        }
    }

    ctx->last_hb_ms = now_ms();
    ctx->last_stat_ms = now_ms();

    LOGI(F_16, "epoll core ready: mode=%s io_threads=1 workers=%d pool=%d delay=%dms heartbeat=%dms exclusive_listen=%s",
         mode ? mode : "?", threads, pool_capacity, delay_ms, heartbeat_ms,
         exclusive ? "yes" : "no");
    LOGI(F_05, "async network ready: non-blocking sockets driven by epoll_wait");
    return 0;
}

void epoll_core_destroy(epoll_ctx_t *ctx)
{
    int i;

    if (!ctx)
        return;
    /* 关闭还挂着的连接 */
    for (i = 0; i < ROOM_MAX_CLIENTS; i++) {
        if (ctx->conns[i]) {
            core_close_conn(ctx, ctx->conns[i]);
            ctx->conns[i] = NULL;
        }
    }
    if (ctx->use_tpool)
        thread_pool_shutdown(&ctx->tpool);
    conn_pool_destroy(&ctx->cpool);
    if (ctx->wake_fd >= 0)
        close(ctx->wake_fd);
    if (ctx->epfd >= 0)
        close(ctx->epfd);
    ctx->wake_fd = ctx->epfd = -1;
}

/* ------------------------------------------------------------------ */
static void core_update_events(epoll_ctx_t *ctx, conn_t *c, int want_out)
{
    struct epoll_event ev;

    if (c->want_out == want_out)
        return;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | (want_out ? EPOLLOUT : 0);
    ev.data.ptr = c;
    if (epoll_ctl(ctx->epfd, EPOLL_CTL_MOD, c->fd, &ev) < 0) {
        LOGW(F_16, "epoll_ctl MOD failed: %s", strerror(errno));
        return;
    }
    c->want_out = want_out;
}

static void core_file_done(epoll_ctx_t *ctx, conn_t *c)
{
    long long el = now_ms() - c->file_start_ms;
    double mbps;

    if (el <= 0)
        el = 1;
    mbps = ((double)c->file_bytes / (1024.0 * 1024.0)) / ((double)el / 1000.0);

    LOGI(F_15, "file transfer done: %s sent %llu bytes in %lldms (%.2f MB/s) method=%s",
         c->file_path, c->file_bytes, el, mbps,
         c->file_copy ? "read/write copy" : "sendfile() zero-copy");

    if (c->file_fd >= 0) {
        close(c->file_fd);
        c->file_fd = -1;
    }
    c->pending_file = 0;
    c->file_copy = 0;
    c->copy_len = c->copy_off = 0;
    (void)ctx;
}

static void core_file_abort(epoll_ctx_t *ctx, conn_t *c, const char *why)
{
    LOGE(F_15, "file transfer aborted (%s): %s", why, strerror(errno));
    if (c->file_fd >= 0) {
        close(c->file_fd);
        c->file_fd = -1;
    }
    c->pending_file = 0;
    c->file_copy = 0;
    c->copy_len = c->copy_off = 0;
    (void)ctx;
}

/* 发送文件：sendfile 零拷贝 / read+write 普通拷贝（用于性能对比） */
static int core_send_file(epoll_ctx_t *ctx, conn_t *c)
{
    if (c->file_fd < 0) {
        c->file_fd = open(c->file_path, O_RDONLY);
        c->file_start_ms = now_ms();
        c->file_bytes = 0;
        if (c->file_fd < 0) {
            LOGE(F_15, "cannot open file: %s (%s)", c->file_path, strerror(errno));
            c->pending_file = 0;
            room_push_text(ctx->room, c->slot, "ERR server cannot open that file\n");
            return 0;
        }
    }

    if (!c->file_copy) {
        /* ---- [F15] sendfile：内核态直接把文件页送进 socket，用户态零拷贝 ---- */
        off_t off = (off_t)c->file_off;
        size_t remain = (size_t)(c->file_size - c->file_off);
        ssize_t n;

        if (remain == 0) {
            core_file_done(ctx, c);
            return 0;
        }
        n = sendfile(c->fd, c->file_fd, &off, remain);
        c->file_off = (long long)off;
        if (n > 0) {
            c->file_bytes += (unsigned long long)n;
            c->bytes_out += (unsigned long long)n;
            if (c->file_off >= c->file_size) {
                core_file_done(ctx, c);
                return 0;
            }
            return 1;   /* 还没发完，继续关注 EPOLLOUT */
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            return 1;
        core_file_abort(ctx, c, "sendfile");
        c->closing = 1;
        return 0;
    }

    /* ---- 对照组：用户态 read + write 拷贝 ---- */
    if (c->copy_buf == NULL) {
        c->copy_buf = (char *)malloc(COPY_CHUNK);
        if (!c->copy_buf) {
            core_file_abort(ctx, c, "malloc");
            return 0;
        }
    }
    if (c->copy_off >= c->copy_len) {
        ssize_t r = read(c->file_fd, c->copy_buf, COPY_CHUNK);
        if (r > 0) {
            c->copy_len = (size_t)r;
            c->copy_off = 0;
        } else if (r == 0) {
            core_file_done(ctx, c);
            return 0;
        } else if (errno == EINTR || errno == EAGAIN) {
            return 1;
        } else {
            core_file_abort(ctx, c, "read");
            c->closing = 1;
            return 0;
        }
    }
    if (c->copy_off < c->copy_len) {
        ssize_t w = write(c->fd, c->copy_buf + c->copy_off, c->copy_len - c->copy_off);
        if (w > 0) {
            c->copy_off += (size_t)w;
            c->file_off += (long long)w;
            c->file_bytes += (unsigned long long)w;
            c->bytes_out += (unsigned long long)w;
            if (c->copy_off < c->copy_len)
                return 1;
            if (c->file_off >= c->file_size) {
                core_file_done(ctx, c);
                return 0;
            }
            return 1;
        }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            return 1;
        core_file_abort(ctx, c, "write");
        c->closing = 1;
        return 0;
    }
    return 0;
}

/* 刷出一个连接：关闭判断 -> 取环形缓冲 -> 写文本 -> 发文件 -> 调整 EPOLLOUT */
static void core_flush_conn(epoll_ctx_t *ctx, conn_t *c)
{
    int want_out = 0;
    int closing;

    pthread_mutex_lock(&c->lock);
    closing = c->closing;
    if (closing && c->inflight == 0) {
        pthread_mutex_unlock(&c->lock);
        core_close_conn(ctx, c);
        return;
    }
    pthread_mutex_unlock(&c->lock);

    if (c->outoff >= c->outlen)
        c->outoff = c->outlen = 0;

    /* 1. 从聊天室出站环形缓冲取数据 */
    if (c->outlen < sizeof(c->outbuf)) {
        size_t n = room_drain(ctx->room, c->slot, c->outbuf + c->outlen,
                             sizeof(c->outbuf) - c->outlen);
        c->outlen += n;
    }

    /* 2. 写文本 */
    if (c->outoff < c->outlen) {
        ssize_t n = write(c->fd, c->outbuf + c->outoff, c->outlen - c->outoff);
        if (n > 0) {
            c->outoff += (size_t)n;
            c->bytes_out += (unsigned long long)n;
            c->last_active_ms = now_ms();
            if (c->outoff >= c->outlen)
                c->outoff = c->outlen = 0;
            else
                want_out = 1;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            want_out = 1;
        } else if (n < 0) {
            c->closing = 1;
            return;
        }
    }

    /* 3. 文件发送：必须等前面的文本（FILE 头）先发完 */
    if (c->pending_file && c->outoff == c->outlen) {
        if (core_send_file(ctx, c))
            want_out = 1;
    }

    /* 4. 事件掩码按需调整 */
    core_update_events(ctx, c, want_out || (c->pending_file ? 1 : 0));
}

static void core_flush_all(epoll_ctx_t *ctx)
{
    int i;

    for (i = 0; i < ROOM_MAX_CLIENTS; i++) {
        conn_t *c = ctx->conns[i];
        if (c)
            core_flush_conn(ctx, c);
    }
}

/* ------------------------------------------------------------------ */
static void core_close_conn(epoll_ctx_t *ctx, conn_t *c)
{
    if (!c)
        return;
    if (c->fd >= 0) {
        epoll_ctl(ctx->epfd, EPOLL_CTL_DEL, c->fd, NULL);
        close(c->fd);
        c->fd = -1;
    }
    if (c->slot >= 0 && c->slot < ROOM_MAX_CLIENTS && ctx->conns[c->slot] == c)
        ctx->conns[c->slot] = NULL;
    room_free_client(ctx->room, c->slot);
    conn_pool_release(&ctx->cpool, c);
    ctx->closed++;
}

static conn_t *core_add_conn(epoll_ctx_t *ctx, int fd)
{
    struct epoll_event ev;
    conn_t *c;
    int slot;

    slot = room_alloc_client(ctx->room, (int)getpid());
    if (slot < 0) {
        LOGW(F_18, "chat room is full, rejecting new connection");
        return NULL;
    }
    /* [F06] 从连接池借一个连接对象 */
    c = conn_pool_acquire(&ctx->cpool, 200);
    if (!c) {
        LOGE(F_06, "connection pool exhausted, rejecting new connection");
        room_free_client(ctx->room, slot);
        return NULL;
    }
    conn_reset(c, fd, slot);
    set_nonblocking(fd);

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.ptr = c;
    if (epoll_ctl(ctx->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        LOGE(F_16, "epoll_ctl ADD failed: %s", strerror(errno));
        room_free_client(ctx->room, slot);
        conn_pool_release(&ctx->cpool, c);
        return NULL;
    }
    ctx->conns[slot] = c;
    ctx->accepted++;
    LOGD(F_05, "new connection fd=%d uses pool slot=%d", fd, slot);
    return c;
}

static void core_on_accept(epoll_ctx_t *ctx)
{
    for (;;) {
        int cfd = accept4(ctx->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            if (errno == EMFILE || errno == ENFILE)
                LOGE(F_05, "out of file descriptors: %s", strerror(errno));
            else if (errno != ECONNABORTED)
                LOGW(F_05, "accept4 returned: %s", strerror(errno));
            break;
        }
        set_sock_opt_keepalive(cfd);
        if (!core_add_conn(ctx, cfd)) {
            LOGW(F_18, "cannot adopt new connection, closing fd=%d", cfd);
            close(cfd);
        }
    }
}

/* ---- 业务处理：内联版本（I/O 线程直接调用） ---- */
static void core_exec_line(epoll_ctx_t *ctx, conn_t *c, const char *line)
{
    room_action_t act;

    room_handle_line(ctx->room, c->slot, line, &act);

    pthread_mutex_lock(&c->lock);
    if (act.disconnect)
        c->closing = 1;
    if (act.has_file) {
        if (c->file_fd >= 0) {
            close(c->file_fd);
            c->file_fd = -1;
        }
        c->pending_file = 1;
        c->file_copy = act.file_copy;
        snprintf(c->file_path, sizeof(c->file_path), "%s", act.file_path);
        c->file_size = act.file_size;
        c->file_off = 0;
        c->copy_len = c->copy_off = 0;
        c->file_bytes = 0;
        c->file_start_ms = now_ms();
    }
    pthread_mutex_unlock(&c->lock);
}

/* ---- 业务处理：工作线程版本 ---- */
static void core_task_fn(void *arg)
{
    cmd_task_t *t = (cmd_task_t *)arg;
    epoll_ctx_t *ctx = t->ctx;
    conn_t *c = t->conn;

    /* [F12] 模拟处理延迟：让并发效果在视频里更直观，同时可测压测延迟 */
    if (ctx->delay_ms > 0)
        usleep((useconds_t)ctx->delay_ms * 1000);

    core_exec_line(ctx, c, t->line);

    pthread_mutex_lock(&c->lock);
    if (c->inflight > 0)
        c->inflight--;
    pthread_mutex_unlock(&c->lock);

    /* 工作线程不碰 socket，只唤醒 I/O 线程去发送 */
    epoll_core_wake(ctx);
    free(t);
}

static void core_handle_line(epoll_ctx_t *ctx, conn_t *c, const char *line)
{
    int closing;

    pthread_mutex_lock(&c->lock);
    closing = c->closing;
    pthread_mutex_unlock(&c->lock);
    if (closing)
        return;

    if (ctx->use_tpool) {
        cmd_task_t *t = (cmd_task_t *)malloc(sizeof(*t));
        if (t) {
            t->ctx = ctx;
            t->conn = c;
            snprintf(t->line, sizeof(t->line), "%s", line);

            pthread_mutex_lock(&c->lock);
            c->inflight++;              /* 保证任务未完成时连接对象不会被释放 */
            pthread_mutex_unlock(&c->lock);

            if (thread_pool_push(&ctx->tpool, core_task_fn, t) == 0)
                return;

            pthread_mutex_lock(&c->lock);
            if (c->inflight > 0)
                c->inflight--;
            pthread_mutex_unlock(&c->lock);
            free(t);
        }
    }
    /* 线程池已关闭或分配失败：退回内联处理 */
    core_exec_line(ctx, c, line);
}

static void core_dispatch_lines(epoll_ctx_t *ctx, conn_t *c)
{
    size_t pos = 0;

    while (pos < c->inlen) {
        char *nl = (char *)memchr(c->inbuf + pos, '\n', c->inlen - pos);
        size_t len;
        char line[ROOM_LINE_MAX];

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
        ctx->lines++;
        if (line[0] == '\0')
            continue;
        core_handle_line(ctx, c, line);
    }
    if (pos > 0) {
        memmove(c->inbuf, c->inbuf + pos, c->inlen - pos);
        c->inlen -= pos;
    }
}

static void core_on_read(epoll_ctx_t *ctx, conn_t *c)
{
    for (;;) {
        ssize_t n;

        if (c->inlen >= sizeof(c->inbuf) - 1) {
            LOGW(F_05, "line too long, closing fd=%d", c->fd);
            c->closing = 1;
            return;
        }
        n = read(c->fd, c->inbuf + c->inlen, sizeof(c->inbuf) - 1 - c->inlen);
        if (n > 0) {
            c->inlen += (size_t)n;
            c->bytes_in += (unsigned long long)n;
            c->last_active_ms = now_ms();
            core_dispatch_lines(ctx, c);
            continue;
        }
        if (n == 0) {
            c->closing = 1;       /* 对端关闭 */
            return;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        c->closing = 1;
        return;
    }
}

/* ------------------------------------------------------------------ */
int epoll_core_add_ctrl(epoll_ctx_t *ctx, int fd, epoll_ctrl_cb cb)
{
    struct epoll_event ev;

    if (!ctx || fd < 0)
        return -1;
    set_nonblocking(fd);
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.ptr = TAG_CTRL;
    if (epoll_ctl(ctx->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        LOGE(F_16, "epoll_ctl ADD control channel failed: %s", strerror(errno));
        return -1;
    }
    ctx->ctrl_fd = fd;
    ctx->ctrl_cb = cb;
    return 0;
}

int epoll_core_adopt(epoll_ctx_t *ctx, int fd)
{
    if (!ctx || fd < 0)
        return -1;
    set_sock_opt_keepalive(fd);
    return core_add_conn(ctx, fd) ? 0 : -1;
}

static void core_print_stats(epoll_ctx_t *ctx)
{
    char cbuf[256], tbuf[256];

    conn_pool_stats(&ctx->cpool, cbuf, sizeof(cbuf));
    if (ctx->use_tpool)
        thread_pool_stats(&ctx->tpool, tbuf, sizeof(tbuf));
    else
        snprintf(tbuf, sizeof(tbuf), "disabled (handled inline by the I/O thread)");

    LOGI(F_18, "stats[%s]: accepted=%llu closed=%llu commands=%llu online=%d",
         ctx->mode_name, ctx->accepted, ctx->closed, ctx->lines,
         room_online_count(ctx->room));
    LOGD(F_06, "conn_pool: %s", cbuf);
    LOGD(F_09, "thread_pool: %s", tbuf);
}

int epoll_core_run(epoll_ctx_t *ctx, volatile sig_atomic_t *stop)
{
    struct epoll_event evs[128];

    LOGI(F_16, "entering epoll event loop (pid=%d)", (int)getpid());

    while (!*stop) {
        int n, i;

        n = epoll_wait(ctx->epfd, evs, ARRAY_LEN(evs), 200);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            LOGE(F_16, "epoll_wait failed: %s", strerror(errno));
            break;
        }

        for (i = 0; i < n; i++) {
            void *p = evs[i].data.ptr;
            uint32_t ev = evs[i].events;

            if (p == TAG_LISTEN) {
                core_on_accept(ctx);
            } else if (p == TAG_WAKE) {
                uint64_t v;
                while (read(ctx->wake_fd, &v, sizeof(v)) == (ssize_t)sizeof(v))
                    ;   /* 清空计数器 */
            } else if (p == TAG_CTRL) {
                if (ctx->ctrl_cb)
                    ctx->ctrl_cb(ctx);
            } else {
                conn_t *c = (conn_t *)p;
                if (ev & (EPOLLERR | EPOLLHUP))
                    c->closing = 1;
                if ((ev & EPOLLIN) && !c->closing)
                    core_on_read(ctx, c);
                if (ev & EPOLLOUT)
                    core_flush_conn(ctx, c);
            }
        }

        /* 定时任务：心跳 [F12] 与统计输出 */
        if (ctx->heartbeat_ms > 0 && now_ms() - ctx->last_hb_ms >= ctx->heartbeat_ms) {
            int sent = room_heartbeat(ctx->room, (int)getpid());
            ctx->last_hb_ms = now_ms();
            LOGD(F_12, "heartbeat pushed to %d online connections", sent);
        }
        if (now_ms() - ctx->last_stat_ms >= 5000) {
            ctx->last_stat_ms = now_ms();
            core_print_stats(ctx);
        }

        /* 统一刷出所有待发数据（同时完成排队中的连接关闭） */
        core_flush_all(ctx);
    }

    LOGI(F_18, "epoll event loop exited (pid=%d)", (int)getpid());
    return 0;
}
