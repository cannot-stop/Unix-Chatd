/*
 * unix-chatd —— UNIX 课程综合项目
 * common.h : 公共定义、特性标签、日志与工具函数
 *
 * 本工程用 [F01] ~ [F18] 标签与《自查表》的 18 项一一对应，
 * 日志里会直接打印特性标签，便于录制视频时定位。
 */
#ifndef UC_COMMON_H
#define UC_COMMON_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <pthread.h>

/* ===================== 特性标签（对照《自查表》） ===================== */
#define F_01 "F01-build-and-run"
#define F_02 "F02-multithread"
#define F_03 "F03-multiprocess"
#define F_04 "F04-sync-network"
#define F_05 "F05-async-network"
#define F_06 "F06-conn-pool"
#define F_07 "F07-mutex"
#define F_08 "F08-condvar"
#define F_09 "F09-thread-pool"
#define F_10 "F10-process-pool"
#define F_11 "F11-ncurses-gui"
#define F_12 "F12-delay-heartbeat"
#define F_13 "F13-pool-threadsafe"
#define F_14 "F14-pool-mutex"
#define F_15 "F15-sendfile-zerocopy"
#define F_16 "F16-epoll"
#define F_17 "F17-prefork"
#define F_18 "F18-modules-combined"

#define ARRAY_LEN(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* ===================== 日志 ===================== */
void log_init(const char *prog, int verbose);
void log_msg(const char *level, const char *feat, const char *fmt, ...);

#define LOGI(feat, ...) log_msg("INFO", (feat), __VA_ARGS__)
#define LOGW(feat, ...) log_msg("WARN", (feat), __VA_ARGS__)
#define LOGE(feat, ...) log_msg("ERR ", (feat), __VA_ARGS__)
#define LOGD(feat, ...) log_msg("DBG ", (feat), __VA_ARGS__)

/* 打印本工程覆盖的 18 项特性清单 */
void feature_banner(const char *mode);

/* ===================== 时间 ===================== */
long long now_ms(void);
void      fmt_now(char *buf, size_t n);

/* ===================== 网络工具 ===================== */
int  set_nonblocking(int fd);
int  set_blocking(int fd);
int  set_sock_opt_keepalive(int fd);
int  create_listen_socket(const char *ip, int port, int backlog, int reuse_port);
int  connect_to_server(const char *ip, int port);
int  send_fd(int sock, int fd_to_send);
int  recv_fd(int sock);
ssize_t write_all(int fd, const void *buf, size_t len);

/* ===================== 服务端参数 ===================== */
typedef struct {
    const char *mode;      /* thread | prefork | procpool | sync */
    const char *ip;        /* 监听地址 */
    int         port;
    int         threads;   /* 线程池线程数 */
    int         workers;   /* 子进程数（prefork / 进程池） */
    int         pool;      /* 连接池容量 */
    int         delay_ms;  /* [F12] 模拟处理延迟 */
    int         heartbeat; /* [F12] 心跳间隔(ms) */
    int         maxclients;/* 聊天室最大连接数 */
    int         verbose;
    const char *filedir;   /* 文件下载目录（DL 命令） */
} server_opts_t;

/* 各运行模式入口 */
int run_mode_thread(const server_opts_t *o);
int run_mode_prefork(const server_opts_t *o);
int run_mode_procpool(const server_opts_t *o);
int run_mode_sync(const server_opts_t *o);

#endif /* UC_COMMON_H */
