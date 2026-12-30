/*
 * thread_pool.c : 线程池实现
 *   [F02] 多线程   [F09] 线程池   [F07] 互斥锁   [F08] 条件变量
 *
 * 约定：任务回调 fn(arg) 负责释放 arg 指向的内存。
 */
#include "thread_pool.h"

static void *worker_main(void *arg)
{
    thread_pool_t *tp = (thread_pool_t *)arg;

    for (;;) {
        tp_task_t *t;

        pthread_mutex_lock(&tp->lock);
        while (tp->head == NULL && !tp->shutdown) {
            /* [F08] 队列为空，睡眠等待新任务（同时释放锁） */
            pthread_cond_wait(&tp->cond, &tp->lock);
        }
        if (tp->shutdown && tp->head == NULL) {
            pthread_mutex_unlock(&tp->lock);
            break;
        }
        /* 取走队头任务 */
        t = tp->head;
        tp->head = t->next;
        if (tp->head == NULL)
            tp->tail = NULL;
        tp->qlen--;
        tp->running++;
        pthread_mutex_unlock(&tp->lock);

        /* 真正执行任务，此时不持锁，多个线程可以并行 */
        if (t) {
            t->fn(t->arg);
            free(t);
        }

        pthread_mutex_lock(&tp->lock);
        tp->running--;
        tp->done_cnt++;
        if (tp->qlen == 0) {
            /* [F08] 通知可能在等待"队列排空"的线程 */
            pthread_cond_broadcast(&tp->empty);
        }
        pthread_mutex_unlock(&tp->lock);
    }
    return NULL;
}

int thread_pool_init(thread_pool_t *tp, int nthreads)
{
    int i;

    if (!tp || nthreads <= 0)
        return -1;
    memset(tp, 0, sizeof(*tp));
    tp->nthreads = nthreads;
    tp->threads = (pthread_t *)calloc((size_t)nthreads, sizeof(pthread_t));
    if (!tp->threads) {
        LOGE(F_09, "thread pool: out of memory");
        return -1;
    }
    pthread_mutex_init(&tp->lock, NULL);
    pthread_cond_init(&tp->cond, NULL);
    pthread_cond_init(&tp->empty, NULL);

    for (i = 0; i < nthreads; i++) {
        if (pthread_create(&tp->threads[i], NULL, worker_main, tp) != 0) {
            LOGE(F_02, "pthread_create failed: %s", strerror(errno));
            tp->nthreads = i;
            return -1;
        }
    }
    LOGI(F_09, "thread pool started: %d worker threads ready", nthreads);
    return 0;
}

int thread_pool_push(thread_pool_t *tp, tp_task_fn fn, void *arg)
{
    tp_task_t *t;

    if (!tp || !fn)
        return -1;
    t = (tp_task_t *)malloc(sizeof(*t));
    if (!t) {
        LOGE(F_09, "thread pool: cannot allocate task node");
        return -1;
    }
    t->fn = fn;
    t->arg = arg;
    t->next = NULL;

    pthread_mutex_lock(&tp->lock);
    if (tp->shutdown) {
        pthread_mutex_unlock(&tp->lock);
        free(t);
        return -1;
    }
    if (tp->tail)
        tp->tail->next = t;
    else
        tp->head = t;
    tp->tail = t;
    tp->qlen++;
    if (tp->qlen > tp->max_qlen)
        tp->max_qlen = tp->qlen;
    /* [F08] 唤醒一个正在等待的工作线程 */
    pthread_cond_signal(&tp->cond);
    pthread_mutex_unlock(&tp->lock);
    return 0;
}

void thread_pool_shutdown(thread_pool_t *tp)
{
    int i;
    tp_task_t *t;

    if (!tp || !tp->threads)
        return;

    pthread_mutex_lock(&tp->lock);
    tp->shutdown = 1;
    pthread_cond_broadcast(&tp->cond);
    pthread_mutex_unlock(&tp->lock);

    for (i = 0; i < tp->nthreads; i++)
        pthread_join(tp->threads[i], NULL);

    /* 清空残留任务 */
    t = tp->head;
    while (t) {
        tp_task_t *nx = t->next;
        free(t->arg);
        free(t);
        t = nx;
    }
    tp->head = tp->tail = NULL;

    pthread_mutex_destroy(&tp->lock);
    pthread_cond_destroy(&tp->cond);
    pthread_cond_destroy(&tp->empty);
    free(tp->threads);
    tp->threads = NULL;
}

void thread_pool_stats(thread_pool_t *tp, char *out, size_t outsz)
{
    if (!tp || !out || outsz == 0)
        return;
    pthread_mutex_lock(&tp->lock);
    snprintf(out, outsz, "threads=%d queue=%d peak_queue=%d running=%d done=%llu",
             tp->nthreads, tp->qlen, tp->max_qlen, tp->running, tp->done_cnt);
    pthread_mutex_unlock(&tp->lock);
}
