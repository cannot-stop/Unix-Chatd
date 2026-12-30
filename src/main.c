/*
 * main.c : 服务端入口
 *
 * 一个可执行文件，四种运行模式，覆盖《自查表》全部 18 项特性：
 *   --mode=thread    单进程 + epoll 异步网络 + 线程池 + 连接池（默认）
 *   --mode=sync      阻塞式同步网络 + 一连接一线程
 *   --mode=prefork   预派生多进程，子进程共享监听套接字
 *   --mode=procpool  进程池，主进程 accept 后用 SCM_RIGHTS 派发 fd
 *
 * [F01] 基础要求：gcc 编译通过，Ubuntu 下直接运行
 */
#include "common.h"
#include "room.h"

static void usage(const char *prog)
{
    fprintf(stderr,
        "\nUsage: %s [options]\n\n"
        "Run modes (--mode):\n"
        "  thread     epoll async network + thread pool + conn pool (default)\n"
        "  sync       blocking sync network + one thread per connection\n"
        "  prefork    pre-forked processes sharing the listen socket\n"
        "  procpool   process pool: master accepts, dispatches fd via SCM_RIGHTS\n\n"
        "Options:\n"
        "  -M, --mode MODE        run mode\n"
        "  -p, --port PORT        listen port (default 9000)\n"
        "  -i, --ip ADDR          listen address (default 0.0.0.0)\n"
        "  -t, --threads N        thread pool size (default 4, 0 = I/O thread only)\n"
        "  -w, --workers N        number of worker processes (default 4)\n"
        "  -c, --pool N           connection pool capacity (default 128)\n"
        "  -d, --delay MS         simulated processing delay in ms (default 0)\n"
        "  -H, --heartbeat MS     heartbeat interval in ms (default 5000, 0 = off)\n"
        "  -m, --maxclients N     max connections in the room (default 256)\n"
        "  -f, --filedir DIR      directory served by DL (default shared)\n"
        "      --list             print the feature coverage list and exit\n"
        "  -v, --verbose          print DEBUG logs (per connection, per round)\n"
        "  -q, --quiet            print errors only\n"
        "  -h, --help             show this help\n\n"
        "Examples:\n"
        "  %s --mode=thread --port 9000 --threads 4\n"
        "  %s --mode=prefork --workers 4 --port 9000\n"
        "  %s --mode=procpool --workers 4 --port 9000\n"
        "  %s --mode=sync --port 9000\n\n",
        prog, prog, prog, prog, prog);
}

static void need_val(const char *opt, char **val, int *i, int argc, char **argv,
                     const char *prog)
{
    if (*val)
        return;
    if (*i + 1 < argc) {
        *val = argv[++*i];
        return;
    }
    fprintf(stderr, "error: option %s needs a value\n", opt);
    usage(prog);
    exit(2);
}

int main(int argc, char **argv)
{
    server_opts_t o;
    int i, list_only = 0;
    const char *prog = argv[0];

    memset(&o, 0, sizeof(o));
    o.mode = "thread";
    o.ip = "0.0.0.0";
    o.port = 9000;
    o.threads = 4;
    o.workers = 4;
    o.pool = 128;
    o.delay_ms = 0;
    o.heartbeat = 5000;
    o.maxclients = 256;
    o.verbose = 1;
    o.filedir = "shared";

    for (i = 1; i < argc; i++) {
        char *a = argv[i];
        char *val = NULL;
        char *eq;

        if (strncmp(a, "--", 2) == 0 && (eq = strchr(a, '=')) != NULL) {
            *eq = '\0';
            val = eq + 1;
        }

        if (!strcmp(a, "--mode") || !strcmp(a, "-M")) {
            need_val(a, &val, &i, argc, argv, prog);
            o.mode = val;
        } else if (!strcmp(a, "--port") || !strcmp(a, "-p")) {
            need_val(a, &val, &i, argc, argv, prog);
            o.port = atoi(val);
        } else if (!strcmp(a, "--ip") || !strcmp(a, "-i")) {
            need_val(a, &val, &i, argc, argv, prog);
            o.ip = val;
        } else if (!strcmp(a, "--threads") || !strcmp(a, "-t")) {
            need_val(a, &val, &i, argc, argv, prog);
            o.threads = atoi(val);
        } else if (!strcmp(a, "--workers") || !strcmp(a, "-w")) {
            need_val(a, &val, &i, argc, argv, prog);
            o.workers = atoi(val);
        } else if (!strcmp(a, "--pool") || !strcmp(a, "-c")) {
            need_val(a, &val, &i, argc, argv, prog);
            o.pool = atoi(val);
        } else if (!strcmp(a, "--delay") || !strcmp(a, "-d")) {
            need_val(a, &val, &i, argc, argv, prog);
            o.delay_ms = atoi(val);
        } else if (!strcmp(a, "--heartbeat") || !strcmp(a, "-H")) {
            need_val(a, &val, &i, argc, argv, prog);
            o.heartbeat = atoi(val);
        } else if (!strcmp(a, "--maxclients") || !strcmp(a, "-m")) {
            need_val(a, &val, &i, argc, argv, prog);
            o.maxclients = atoi(val);
        } else if (!strcmp(a, "--filedir") || !strcmp(a, "-f")) {
            need_val(a, &val, &i, argc, argv, prog);
            o.filedir = val;
        } else if (!strcmp(a, "--list")) {
            list_only = 1;
        } else if (!strcmp(a, "--quiet") || !strcmp(a, "-q")) {
            o.verbose = 0;
        } else if (!strcmp(a, "--verbose") || !strcmp(a, "-v")) {
            o.verbose = 2;
        } else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            usage(prog);
            return 0;
        } else {
            fprintf(stderr, "error: unknown option %s\n", a);
            usage(prog);
            return 2;
        }
    }

    log_init("chatserver", o.verbose);

    if (list_only) {
        feature_banner(o.mode);
        return 0;
    }

    if (o.port <= 0 || o.port > 65535) {
        fprintf(stderr, "error: invalid port %d\n", o.port);
        return 2;
    }
    if (o.pool > ROOM_MAX_CLIENTS)
        o.pool = ROOM_MAX_CLIENTS;

    feature_banner(o.mode);

    if (strcmp(o.mode, "thread") == 0)
        return run_mode_thread(&o);
    if (strcmp(o.mode, "sync") == 0)
        return run_mode_sync(&o);
    if (strcmp(o.mode, "prefork") == 0)
        return run_mode_prefork(&o);
    if (strcmp(o.mode, "procpool") == 0)
        return run_mode_procpool(&o);

    fprintf(stderr, "error: unknown mode '%s'\n", o.mode);
    usage(prog);
    return 2;
}
