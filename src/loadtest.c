/*
 * loadtest.c : 并发压力与延迟测试工具
 *
 * 用法:
 *   ./loadtest -h 127.0.0.1 -p 9000 -c 50 -m 20 -i 50
 *
 * 每个虚拟用户一个线程：LOGIN 之后循环发送 SAY <唯一标记>，
 * 服务器会把消息广播给所有人（含发送者本人），因此可以用"发出到收到自己这条消息"
 * 的时间差来衡量服务端处理延迟。这能直观展示 --delay 模拟延迟、线程池并发、
 * epoll 多路复用的效果。
 */
#include "common.h"
#include <sys/select.h>

typedef struct {
    int    idx;
    char   host[64];
    int    port;
    int    msgs;
    int    interval_ms;
    /* 结果 */
    int    sent;
    int    echo;
    int    total_rx;
    int    errors;
    long long lat_min, lat_max;
    long long lat_sum;
    long long *lat_samples;
    int    lat_n;
} lt_client_t;

typedef struct {
    int  fd;
    char buf[16384];
    size_t len;
} lread_t;

/* 读一行，超时返回 -1 */
static int lread_line(lread_t *r, char *out, size_t outcap, int timeout_ms)
{
    long long deadline = now_ms() + timeout_ms;

    for (;;) {
        char *nl = (char *)memchr(r->buf, '\n', r->len);
        long long remain;
        fd_set rfds;
        struct timeval tv;
        int pr;
        ssize_t n;

        if (nl) {
            size_t len = (size_t)(nl - r->buf);
            size_t c = len < outcap - 1 ? len : outcap - 1;
            memcpy(out, r->buf, c);
            out[c] = '\0';
            while (c > 0 && out[c - 1] == '\r')
                out[--c] = '\0';
            memmove(r->buf, nl + 1, r->len - len - 1);
            r->len -= len + 1;
            return 0;
        }
        if (r->len >= sizeof(r->buf) - 1)
            return -2;

        remain = deadline - now_ms();
        if (remain <= 0)
            return -1;

        FD_ZERO(&rfds);
        FD_SET(r->fd, &rfds);
        tv.tv_sec = (time_t)(remain / 1000);
        tv.tv_usec = (suseconds_t)((remain % 1000) * 1000);
        pr = select(r->fd + 1, &rfds, NULL, NULL, &tv);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            return -4;
        }
        if (pr == 0)
            continue;               /* 回到循环顶部检查超时 */

        n = read(r->fd, r->buf + r->len, sizeof(r->buf) - r->len);
        if (n > 0) {
            r->len += (size_t)n;
        } else if (n == 0) {
            return -3;
        } else if (errno != EINTR && errno != EAGAIN) {
            return -4;
        }
    }
}

static void *client_thread(void *argp)
{
    lt_client_t *c = (lt_client_t *)argp;
    lread_t rd;
    char line[1024];
    char nick[64];
    int i;

    memset(&rd, 0, sizeof(rd));
    rd.fd = connect_to_server(c->host, c->port);
    if (rd.fd < 0) {
        c->errors++;
        return NULL;
    }

    snprintf(nick, sizeof(nick), "load%03d", c->idx);
    {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "LOGIN %s\n", nick);
        write_all(rd.fd, cmd, strlen(cmd));
    }
    /* 等待登录成功 */
    for (i = 0; i < 50; i++) {
        if (lread_line(&rd, line, sizeof(line), 3000) < 0) {
            c->errors++;
            close(rd.fd);
            return NULL;
        }
        if (strncmp(line, "OK LOGIN", 8) == 0)
            break;
    }

    for (i = 0; i < c->msgs; i++) {
        char token[64];
        char cmd[128];
        long long t0 = now_ms();
        int got = 0;
        int guard = 0;

        snprintf(token, sizeof(token), "tok-%03d-%04d", c->idx, i);
        snprintf(cmd, sizeof(cmd), "SAY %s\n", token);
        if (write_all(rd.fd, cmd, strlen(cmd)) != (ssize_t)strlen(cmd)) {
            c->errors++;
            break;
        }
        c->sent++;

        /* 读到自己这条广播消息为止 */
        while (!got && guard++ < 2000) {
            long long lat;

            if (lread_line(&rd, line, sizeof(line), 3000) < 0) {
                c->errors++;
                got = 1;
                break;
            }
            c->total_rx++;
            if (strncmp(line, "MSG ", 4) == 0 && strstr(line, token) != NULL) {
                lat = now_ms() - t0;
                c->echo++;
                c->lat_sum += lat;
                if (c->lat_n < c->msgs || c->lat_n == 0) {
                    if (c->lat_n == 0 || lat < c->lat_min)
                        c->lat_min = lat;
                    if (lat > c->lat_max)
                        c->lat_max = lat;
                }
                if (c->lat_samples && c->lat_n < c->msgs)
                    c->lat_samples[c->lat_n] = lat;
                c->lat_n++;
                got = 1;
            }
        }
        if (c->interval_ms > 0)
            usleep((useconds_t)c->interval_ms * 1000);
    }

    {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "QUIT\n");
        write_all(rd.fd, cmd, strlen(cmd));
    }
    usleep(50000);
    close(rd.fd);
    return NULL;
}

static int cmp_ll(const void *a, const void *b)
{
    long long x = *(const long long *)a;
    long long y = *(const long long *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1";
    int port = 9000;
    int nclients = 20;
    int msgs = 10;
    int interval_ms = 50;
    int i;
    pthread_t *tids;
    lt_client_t *cl;
    long long t0, t1;
    int total_sent = 0, total_echo = 0, total_rx = 0, total_err = 0, total_n = 0;
    long long lat_min = -1, lat_max = 0, lat_sum = 0;

    for (i = 1; i < argc; i++) {
        if ((!strcmp(argv[i], "-h") || !strcmp(argv[i], "--host")) && i + 1 < argc)
            host = argv[++i];
        else if ((!strcmp(argv[i], "-p") || !strcmp(argv[i], "--port")) && i + 1 < argc)
            port = atoi(argv[++i]);
        else if ((!strcmp(argv[i], "-c") || !strcmp(argv[i], "--clients")) && i + 1 < argc)
            nclients = atoi(argv[++i]);
        else if ((!strcmp(argv[i], "-m") || !strcmp(argv[i], "--msgs")) && i + 1 < argc)
            msgs = atoi(argv[++i]);
        else if ((!strcmp(argv[i], "-i") || !strcmp(argv[i], "--interval")) && i + 1 < argc)
            interval_ms = atoi(argv[++i]);
        else {
            fprintf(stderr,
                "usage: %s [-h host] [-p port] [-c clients] [-m msgs_per_client] [-i interval_ms]\n",
                argv[0]);
            return 2;
        }
    }
    if (nclients <= 0)
        nclients = 1;
    if (nclients > 250)
        nclients = 250;

    log_init("loadtest", 0);
    signal(SIGPIPE, SIG_IGN);

    tids = (pthread_t *)calloc((size_t)nclients, sizeof(pthread_t));
    cl = (lt_client_t *)calloc((size_t)nclients, sizeof(lt_client_t));

    for (i = 0; i < nclients; i++) {
        cl[i].idx = i;
        snprintf(cl[i].host, sizeof(cl[i].host), "%s", host);
        cl[i].port = port;
        cl[i].msgs = msgs;
        cl[i].interval_ms = interval_ms;
        cl[i].lat_min = -1;
        cl[i].lat_samples = (long long *)calloc((size_t)(msgs > 0 ? msgs + 1 : 1), sizeof(long long));
    }

    printf("==== load test start: clients=%d msgs_per_client=%d interval=%dms target=%s:%d ====\n",
           nclients, msgs, interval_ms, host, port);
    fflush(stdout);

    t0 = now_ms();
    for (i = 0; i < nclients; i++) {
        if (pthread_create(&tids[i], NULL, client_thread, &cl[i]) != 0) {
            fprintf(stderr, "failed to create thread\n");
            cl[i].errors++;
        }
    }
    for (i = 0; i < nclients; i++)
        pthread_join(tids[i], NULL);
    t1 = now_ms();

    {
        long long *all = (long long *)calloc((size_t)(nclients * (msgs + 1)), sizeof(long long));
        int an = 0;

        for (i = 0; i < nclients; i++) {
            int k;

            total_sent += cl[i].sent;
            total_echo += cl[i].echo;
            total_rx += cl[i].total_rx;
            total_err += cl[i].errors;
            lat_sum += cl[i].lat_sum;
            total_n += cl[i].lat_n;
            if (cl[i].lat_min >= 0 && (lat_min < 0 || cl[i].lat_min < lat_min))
                lat_min = cl[i].lat_min;
            if (cl[i].lat_max > lat_max)
                lat_max = cl[i].lat_max;
            for (k = 0; k < cl[i].lat_n; k++)
                all[an++] = cl[i].lat_samples[k];
        }

        printf("==== load test done: total %lld ms ====\n", t1 - t0);
        printf("sent=%d echoes=%d broadcasts_received=%d errors=%d\n",
               total_sent, total_echo, total_rx, total_err);
        if (total_n > 0) {
            qsort(all, (size_t)an, sizeof(long long), cmp_ll);
            printf("round-trip latency: min=%lldms avg=%.2fms p95=%lldms max=%lldms\n",
                   lat_min, (double)lat_sum / (double)total_n,
                   an > 0 ? all[(int)(an * 0.95)] : 0, lat_max);
        } else {
            printf("no echo received, please check the server\n");
        }
        if (t1 > t0)
            printf("throughput: %.1f messages/sec\n", (double)total_echo * 1000.0 / (double)(t1 - t0));
        free(all);
    }

    for (i = 0; i < nclients; i++)
        free(cl[i].lat_samples);
    free(cl);
    free(tids);
    return total_err > 0 ? 1 : 0;
}
