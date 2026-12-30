/* common.c : 日志、时间、网络工具 */
#include "common.h"

static const char *g_prog = "uc";
static int g_verbose = 1;

void log_init(const char *prog, int verbose)
{
    g_prog = prog ? prog : "uc";
    g_verbose = verbose;
}

static void time_tag(char *buf, size_t n)
{
    struct timeval tv;
    struct tm tmv;
    gettimeofday(&tv, NULL);
    localtime_r(&tv.tv_sec, &tmv);
    snprintf(buf, n, "%02d:%02d:%02d.%03d",
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)(tv.tv_usec / 1000));
}

void log_msg(const char *level, const char *feat, const char *fmt, ...)
{
    char t[32];
    char msg[1024];
    va_list ap;

    /* verbose 级别: 0=只报错  1=INFO(默认)  2=DEBUG */
    if (strcmp(level, "DBG ") == 0 && g_verbose < 2)
        return;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    time_tag(t, sizeof(t));
    fprintf(stderr, "%s [%s] %s pid=%-6d ", t, g_prog, level, (int)getpid());
    if (feat)
        fprintf(stderr, "[%s] ", feat);
    fprintf(stderr, "%s\n", msg);
    fflush(stderr);
}

long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

void fmt_now(char *buf, size_t n)
{
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(buf, n, "%Y-%m-%d %H:%M:%S", &tmv);
}

void feature_banner(const char *mode)
{
    static const char *rows[][2] = {
        { F_01,  "gcc -Wall 编译通过，Ubuntu 原生运行" },
        { F_02,  "pthread 创建多线程（线程池/同步模式每连接线程）" },
        { F_03,  "fork 创建多进程（prefork / 进程池 worker）" },
        { F_04,  "--mode=sync 阻塞 socket 同步网络服务" },
        { F_05,  "--mode=thread 非阻塞 socket + epoll 异步网络服务" },
        { F_06,  "连接池：预分配 conn 对象，acquire/release 复用" },
        { F_07,  "pthread_mutex_lock 保护连接池与聊天室共享状态" },
        { F_08,  "pthread_cond_timedwait 在池空时等待、归还时唤醒" },
        { F_09,  "线程池：任务队列 + 工作线程并行处理请求" },
        { F_10,  "进程池：master accept 后通过 SCM_RIGHTS 派发 fd" },
        { F_11,  "ncurses 聊天客户端 chatclient（窗口/颜色/状态栏）" },
        { F_12,  "heartbeat 心跳推送 + --delay 模拟网络/处理延迟" },
        { F_13,  "连接池统计量加锁更新，多线程安全" },
        { F_14,  "连接池互斥使用，杜绝重复分配竞态" },
        { F_15,  "sendfile() 零拷贝发送文件（--copy 可对比普通拷贝）" },
        { F_16,  "epoll_create1 / epoll_wait 高效 I/O 多路复用" },
        { F_17,  "--mode=prefork 主进程预派生 worker 共享监听套接字" },
        { F_18,  "线程池 + 聊天室 + 连接池 + epoll 多模块整合" },
    };
    int i;

    fprintf(stderr, "\n================ 特性覆盖清单（对应《自查表》）================\n");
    for (i = 0; i < ARRAY_LEN(rows); i++)
        fprintf(stderr, "  [x] %-22s %s\n", rows[i][0], rows[i][1]);
    fprintf(stderr, "  当前运行模式: %s\n", mode ? mode : "(未指定)");
    fprintf(stderr, "================================================================\n\n");
    fflush(stderr);
}

int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

int set_blocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    return fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
}

int set_sock_opt_keepalive(int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    return 0;
}

int create_listen_socket(const char *ip, int port, int backlog, int reuse_port)
{
    int fd, one = 1;
    struct sockaddr_in addr;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        LOGE(NULL, "socket() 失败: %s", strerror(errno));
        return -1;
    }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
    if (reuse_port)
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    if (!ip || strcmp(ip, "0.0.0.0") == 0)
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    else if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        LOGE(NULL, "非法 IP: %s", ip);
        close(fd);
        return -1;
    }

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        LOGE(NULL, "bind(%s:%d) 失败: %s", ip ? ip : "0.0.0.0", port, strerror(errno));
        close(fd);
        return -1;
    }
    if (listen(fd, backlog) < 0) {
        LOGE(NULL, "listen() 失败: %s", strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

int connect_to_server(const char *ip, int port)
{
    int fd;
    struct sockaddr_in addr;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    set_sock_opt_keepalive(fd);
    return fd;
}

ssize_t write_all(int fd, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    size_t done = 0;

    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n > 0) {
            done += (size_t)n;
        } else if (n < 0) {
            if (errno == EINTR)
                continue;
            return done > 0 ? (ssize_t)done : -1;
        } else {
            break;
        }
    }
    return (ssize_t)done;
}

/* ------------------------------------------------------------------ *
 * 通过 UNIX 域套接字传递文件描述符（SCM_RIGHTS）
 * [F03] 多进程 + [F10] 进程池：master accept 到的连接交给 worker 进程
 * ------------------------------------------------------------------ */
int send_fd(int sock, int fd_to_send)
{
    struct msghdr msg;
    struct iovec iov;
    char buf[1];
    char cbuf[CMSG_SPACE(sizeof(int))];
    struct cmsghdr *cmsg;

    memset(&msg, 0, sizeof(msg));
    memset(cbuf, 0, sizeof(cbuf));
    buf[0] = 'F';

    iov.iov_base = buf;
    iov.iov_len = 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd_to_send, sizeof(int));
    msg.msg_controllen = CMSG_SPACE(sizeof(int));

    if (sendmsg(sock, &msg, 0) < 0) {
        LOGE(F_10, "sendmsg(SCM_RIGHTS) 失败: %s", strerror(errno));
        return -1;
    }
    return 0;
}

int recv_fd(int sock)
{
    struct msghdr msg;
    struct iovec iov;
    char buf[64];
    char cbuf[CMSG_SPACE(sizeof(int))];
    struct cmsghdr *cmsg;
    ssize_t n;
    int fd = -1;

    memset(&msg, 0, sizeof(msg));
    memset(cbuf, 0, sizeof(cbuf));
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    n = recvmsg(sock, &msg, 0);
    if (n <= 0) {
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            LOGE(F_10, "recvmsg 失败: %s", strerror(errno));
        return -1;
    }
    for (cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
            break;
        }
    }
    return fd;
}
