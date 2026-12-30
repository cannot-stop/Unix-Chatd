/*
 * thread_pool.h : 线程池
 *
 * [F02] 多线程  ：pthread_create 创建固定数量的工作线程
 * [F09] 线程池  ：任务队列 + 工作线程循环取任务，避免频繁创建/销毁线程
 * [F07] 互斥锁  ：pthread_mutex_lock 保护任务队列
 * [F08] 条件变量：队列空时 pthread_cond_wait 睡眠，有新任务时 pthread_cond_signal 唤醒
 */
#ifndef UC_THREAD_POOL_H
#define UC_THREAD_POOL_H

#include "common.h"

typedef void (*tp_task_fn)(void *arg);

typedef struct tp_task {
    tp_task_fn      fn;
    void           *arg;
    struct tp_task *next;
} tp_task_t;

typedef struct {
    pthread_t       *threads;
    int              nthreads;
    int              shutdown;
    tp_task_t       *head, *tail;
    int              qlen;
    int              max_qlen;
    int              running;      /* 正在执行任务的线程数 */
    pthread_mutex_t  lock;         /* [F07] */
    pthread_cond_t   cond;         /* [F08] 有任务可取 */
    pthread_cond_t   empty;        /* [F08] 队列已空 */
    unsigned long long done_cnt;   /* 已完成任务数 */
} thread_pool_t;

int  thread_pool_init(thread_pool_t *tp, int nthreads);
int  thread_pool_push(thread_pool_t *tp, tp_task_fn fn, void *arg);
void thread_pool_shutdown(thread_pool_t *tp);
void thread_pool_stats(thread_pool_t *tp, char *out, size_t outsz);

#endif /* UC_THREAD_POOL_H */
