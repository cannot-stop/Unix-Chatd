/*
 * epoll_core.h : 异步 I/O 核心（epoll + 线程池 + 连接池 + sendfile）
 *
 * 线程模型：
 *   一个 I/O 线程（跑 epoll_wait）  <-- 独占所有 socket 的读写、accept、sendfile
 *   N 个工作线程（线程池）         <-- 只做业务计算，不碰 socket
 *   工作线程处理完把结果写进"聊天室出站环形缓冲"，再通过 eventfd 唤醒 I/O 线程发送。
 *
 * [F05] 异步网络   ：非阻塞 socket + epoll 事件驱动
 * [F16] epoll      ：epoll_create1 / epoll_ctl / epoll_wait
 * [F15] sendfile   ：零拷贝发送文件（--copy 选项可切换为 read/write 对比）
 * [F12] 心跳/延迟  ：心跳推送 + 可选的处理延迟
 */
#ifndef UC_EPOLL_CORE_H
#define UC_EPOLL_CORE_H

#include "common.h"
#include "room.h"
#include "conn_pool.h"
#include "thread_pool.h"

typedef struct epoll_ctx epoll_ctx_t;
typedef void (*epoll_ctrl_cb)(epoll_ctx_t *ctx);

struct epoll_ctx {
    /* 配置 */
    int         threads;          /* 线程池大小，0 = 在 I/O 线程内联处理 */
    int         delay_ms;         /* [F12] 模拟处理延迟 */
    int         heartbeat_ms;     /* [F12] 心跳间隔，0 = 关闭 */
    int         exclusive;        /* [F17] 监听 fd 是否使用 EPOLLEXCLUSIVE */
    const char *mode_name;

    /* 运行时对象 */
    room_t       *room;
    conn_pool_t   cpool;
    thread_pool_t tpool;
    int           use_tpool;
    int           epfd;
    int           listen_fd;      /* 可为 -1（进程池 worker 不持有监听 fd） */
    int           wake_fd;        /* eventfd，用于唤醒 I/O 线程 */
    int           ctrl_fd;        /* 进程池控制连接，可为 -1 */
    epoll_ctrl_cb ctrl_cb;

    conn_t *conns[ROOM_MAX_CLIENTS];   /* slot -> conn 映射 */

    /* 统计 */
    unsigned long long accepted, closed, lines;
    long long last_hb_ms, last_stat_ms;
};

int  epoll_core_init(epoll_ctx_t *ctx, room_t *room, int listen_fd, const char *mode,
                     int threads, int pool_capacity, int delay_ms, int heartbeat_ms,
                     int exclusive);
int  epoll_core_run(epoll_ctx_t *ctx, volatile sig_atomic_t *stop);
void epoll_core_destroy(epoll_ctx_t *ctx);

/* 把外部（如进程池 master 传来）的已连接 fd 纳入 epoll 管理，只能在 I/O 线程调用 */
int  epoll_core_adopt(epoll_ctx_t *ctx, int fd);

/* 唤醒 I/O 线程（工作线程调用） */
void epoll_core_wake(epoll_ctx_t *ctx);

/* 注册控制通道 fd（进程池 worker 用它接收 master 派发过来的连接 fd） */
int  epoll_core_add_ctrl(epoll_ctx_t *ctx, int fd, epoll_ctrl_cb cb);

#endif /* UC_EPOLL_CORE_H */
