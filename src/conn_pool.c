/*
 * conn_pool.c : 连接池实现
 *   [F06] 预分配 + 复用        [F07] 互斥锁
 *   [F08] 条件变量等待/唤醒    [F13][F14] 线程安全、无竞态
 */
#include "conn_pool.h"
#include <time.h>

int conn_pool_init(conn_pool_t *p, int capacity)
{
    int i;

    if (!p || capacity <= 0)
        return -1;
    memset(p, 0, sizeof(*p));
    if (capacity > 512)
        capacity = 512;

    p->items = (conn_t *)calloc((size_t)capacity, sizeof(conn_t));
    if (!p->items) {
        LOGE(F_06, "conn pool: out of memory");
        return -1;
    }
    p->capacity = capacity;
    p->created = capacity;
    p->create_ms = now_ms();

    for (i = 0; i < capacity; i++) {
        conn_t *c = &p->items[i];
        c->fd = -1;
        c->slot = -1;
        c->file_fd = -1;
        c->copy_buf = NULL;
        pthread_mutex_init(&c->lock, NULL);
        /* 头插法建立空闲链表 */
        c->next = p->free_list;
        p->free_list = c;
    }

    pthread_mutex_init(&p->lock, NULL);
    pthread_cond_init(&p->cond, NULL);

    LOGI(F_06, "conn pool ready: %d conn objects pre-allocated, %d bytes each, %d bytes total",
         capacity, (int)sizeof(conn_t), (int)(capacity * sizeof(conn_t)));
    return 0;
}

void conn_pool_destroy(conn_pool_t *p)
{
    int i;

    if (!p || !p->items)
        return;
    for (i = 0; i < p->capacity; i++) {
        if (p->items[i].copy_buf)
            free(p->items[i].copy_buf);
        pthread_mutex_destroy(&p->items[i].lock);
    }
    pthread_mutex_destroy(&p->lock);
    pthread_cond_destroy(&p->cond);
    free(p->items);
    p->items = NULL;
    p->free_list = NULL;
}

void conn_reset(conn_t *c, int fd, int slot)
{
    if (!c)
        return;
    c->in_use = 1;
    c->fd = fd;
    c->slot = slot;
    c->closing = 0;
    c->inflight = 0;
    c->want_out = 0;
    c->pending_file = 0;
    c->file_copy = 0;
    if (c->file_fd >= 0)
        close(c->file_fd);
    c->file_fd = -1;
    c->file_size = 0;
    c->file_off = 0;
    c->file_start_ms = 0;
    c->file_bytes = 0;
    c->file_path[0] = '\0';
    c->copy_len = 0;
    c->copy_off = 0;
    c->inlen = 0;
    c->outlen = 0;
    c->outoff = 0;
    c->bytes_in = 0;
    c->bytes_out = 0;
    c->last_active_ms = now_ms();
    c->next = NULL;
}

static void deadline_after(struct timespec *ts, int ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

conn_t *conn_pool_acquire(conn_pool_t *p, int timeout_ms)
{
    conn_t *c = NULL;

    if (!p || !p->items)
        return NULL;

    pthread_mutex_lock(&p->lock);            /* [F07] 互斥锁 */

    while (p->free_list == NULL) {
        if (timeout_ms == 0) {               /* 非阻塞取用 */
            p->miss_cnt++;
            pthread_mutex_unlock(&p->lock);
            return NULL;
        }
        p->waiting++;
        if (timeout_ms < 0) {
            /* 无限等待：典型的生产者-消费者条件变量用法 */
            pthread_cond_wait(&p->cond, &p->lock);        /* [F08] 条件变量 */
        } else {
            struct timespec ts;
            deadline_after(&ts, timeout_ms);
            if (pthread_cond_timedwait(&p->cond, &p->lock, &ts) == ETIMEDOUT) {
                p->waiting--;
                if (p->free_list == NULL) {
                    p->miss_cnt++;
                    pthread_mutex_unlock(&p->lock);
                    LOGW(F_08, "conn pool exhausted: timed out after %d ms", timeout_ms);
                    return NULL;
                }
                break;
            }
        }
        p->waiting--;
    }

    c = p->free_list;
    p->free_list = c->next;
    c->next = NULL;
    c->in_use = 1;
    p->in_use++;
    p->acquire_cnt++;
    if (p->acquire_cnt > (unsigned long long)p->capacity)
        p->reuse_cnt++;

    pthread_mutex_unlock(&p->lock);
    return c;
}

void conn_pool_release(conn_pool_t *p, conn_t *c)
{
    if (!p || !c)
        return;

    /* 关掉还开着的文件描述符（文件传输被打断的情况） */
    pthread_mutex_lock(&c->lock);
    if (c->file_fd >= 0) {
        close(c->file_fd);
        c->file_fd = -1;
    }
    c->pending_file = 0;
    c->in_use = 0;
    pthread_mutex_unlock(&c->lock);

    pthread_mutex_lock(&p->lock);
    c->next = p->free_list;
    p->free_list = c;
    if (p->in_use > 0)
        p->in_use--;
    p->release_cnt++;
    /* [F08] 唤醒正在等待连接的线程 */
    pthread_cond_signal(&p->cond);
    pthread_mutex_unlock(&p->lock);
}

void conn_pool_stats(conn_pool_t *p, char *out, size_t outsz)
{
    int in_use, waiting;
    unsigned long long acq, rel, miss, reuse;

    if (!p || !out || outsz == 0)
        return;
    pthread_mutex_lock(&p->lock);
    in_use = p->in_use;
    waiting = p->waiting;
    acq = p->acquire_cnt;
    rel = p->release_cnt;
    miss = p->miss_cnt;
    reuse = p->reuse_cnt;
    pthread_mutex_unlock(&p->lock);

    snprintf(out, outsz,
             "capacity=%d in_use=%d free=%d waiting=%d acquire=%llu release=%llu reuse=%llu miss=%llu",
             p->capacity, in_use, p->capacity - in_use, waiting, acq, rel, reuse, miss);
}
