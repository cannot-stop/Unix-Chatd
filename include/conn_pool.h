/*
 * conn_pool.h : 连接池
 *
 * [F06] 连接池功能实现：启动时一次性预分配 N 个连接对象（含收发缓冲），
 *       连接到来时 acquire、断开时 release，避免频繁 malloc/free 与
 *       内存碎片，也把并发的连接数控制在可预期范围内。
 * [F07] 互斥锁  ：pthread_mutex_lock 保护空闲链表与统计量
 * [F08] 条件变量：池空时 pthread_cond_timedwait 等待，归还时 pthread_cond_signal 唤醒
 * [F13] 线程安全：所有共享字段都在锁内读写
 * [F14] 互斥机制：一个连接对象同一时刻只会被一个线程持有，杜绝重复分配竞态
 */
#ifndef UC_CONN_POOL_H
#define UC_CONN_POOL_H

#include "common.h"

#define CONN_INBUF_SZ  4096
#define CONN_OUTBUF_SZ 16384

typedef struct conn {
    int  in_use;               /* 1 = 已被借出 */
    int  fd;                   /* 对应的套接字 */
    int  slot;                 /* 在聊天室中的连接槽位 */
    int  closing;              /* 1 = 准备关闭 */
    int  inflight;             /* 该连接上仍在处理中的任务数 */
    int  want_out;             /* epoll 事件里是否已注册 EPOLLOUT */

    /* 发送文件状态（[F15] sendfile / 普通拷贝对比） */
    int  pending_file;
    int  file_copy;
    int  file_fd;
    long long file_size;
    long long file_off;
    long long file_start_ms;
    unsigned long long file_bytes;
    char file_path[512];
    char *copy_buf;            /* 普通拷贝用的中转缓冲（按需分配） */
    size_t copy_len, copy_off;

    /* 收发缓冲 */
    char   inbuf[CONN_INBUF_SZ];
    size_t inlen;
    char   outbuf[CONN_OUTBUF_SZ];
    size_t outlen, outoff;

    /* 统计 */
    long long          last_active_ms;
    unsigned long long bytes_in, bytes_out;

    pthread_mutex_t lock;      /* 保护本连接的异步状态（工作线程 <-> I/O 线程） */
    struct conn *next;         /* 空闲链表 */
} conn_t;

typedef struct {
    conn_t *items;             /* 连续分配的连接数组 */
    conn_t *free_list;         /* 空闲链表 */
    pthread_mutex_t lock;      /* [F07] 保护连接池 */
    pthread_cond_t  cond;      /* [F08] 池空时等待归还 */
    int  capacity;             /* 池容量 */
    int  created;              /* 已创建的对象数 */
    int  in_use;               /* 当前借出数 */
    int  waiting;              /* 正在等待的线程数 */
    unsigned long long acquire_cnt;
    unsigned long long release_cnt;
    unsigned long long miss_cnt;
    unsigned long long reuse_cnt;
    long long create_ms;
} conn_pool_t;

int   conn_pool_init(conn_pool_t *p, int capacity);
void  conn_pool_destroy(conn_pool_t *p);

/* 借一个连接，timeout_ms<0 表示无限等待；超时返回 NULL */
conn_t *conn_pool_acquire(conn_pool_t *p, int timeout_ms);
void    conn_pool_release(conn_pool_t *p, conn_t *c);

/* 初始化/复位一个连接的业务字段（不重新初始化锁） */
void conn_reset(conn_t *c, int fd, int slot);

void conn_pool_stats(conn_pool_t *p, char *out, size_t outsz);

#endif /* UC_CONN_POOL_H */
