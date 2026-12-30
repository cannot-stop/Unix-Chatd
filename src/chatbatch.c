/*
 * chatbatch.c : 自动化测试用的批处理客户端（非交互）
 *
 * 用法:
 *   ./chatbatch -h 127.0.0.1 -p 9000 -c "LOGIN alice" -c "SAY hello" -l 1
 *
 * 按顺序发送 -c 指定的命令，然后监听 -l 秒，把收到的所有内容打印到标准输出，
 * 供 test/test.sh 做自动化断言。收到 FILE 头时会跳过并保存二进制数据。
 */
#include "common.h"
#include "room.h"
#include <sys/select.h>
#include <sys/stat.h>

#define MAX_CMDS 32
#define DL_DIR   "downloads"

static char g_cmds[MAX_CMDS][ROOM_LINE_MAX];
static int  g_ncmds = 0;

static int send_line(int fd, const char *line)
{
    char buf[ROOM_LINE_MAX + 8];
    int len = snprintf(buf, sizeof(buf), "%s\n", line);
    return write_all(fd, buf, (size_t)len) == len ? 0 : -1;
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1";
    int port = 9000;
    int listen_sec = 1;
    int wait_ms = 120;
    int timeout_ms = 5000;
    int i, fd, rc = 0;
    char inbuf[65536];
    size_t inlen = 0;
    long long deadline;
    FILE *dl_fp = NULL;
    long long dl_size = 0, dl_got = 0;
    char dl_name[256] = "";

    for (i = 1; i < argc; i++) {
        if ((!strcmp(argv[i], "-h") || !strcmp(argv[i], "--host")) && i + 1 < argc)
            host = argv[++i];
        else if ((!strcmp(argv[i], "-p") || !strcmp(argv[i], "--port")) && i + 1 < argc)
            port = atoi(argv[++i]);
        else if ((!strcmp(argv[i], "-c") || !strcmp(argv[i], "--cmd")) && i + 1 < argc) {
            if (g_ncmds < MAX_CMDS)
                snprintf(g_cmds[g_ncmds++], ROOM_LINE_MAX, "%s", argv[++i]);
            else
                i++;
        } else if ((!strcmp(argv[i], "-l") || !strcmp(argv[i], "--listen")) && i + 1 < argc)
            listen_sec = atoi(argv[++i]);
        else if ((!strcmp(argv[i], "-w") || !strcmp(argv[i], "--wait")) && i + 1 < argc)
            wait_ms = atoi(argv[++i]);
        else {
            fprintf(stderr,
                "usage: %s [-h host] [-p port] [-c command]... [-l listen_sec] [-w delay_ms]\n",
                argv[0]);
            return 2;
        }
    }

    log_init("chatbatch", 0);
    signal(SIGPIPE, SIG_IGN);

    fd = connect_to_server(host, port);
    if (fd < 0) {
        fprintf(stderr, "connect %s:%d failed: %s\n", host, port, strerror(errno));
        return 1;
    }
    printf("#CONNECTED %s:%d\n", host, port);
    fflush(stdout);

    /* 先注册超时，避免服务器无响应时卡死 */
    {
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }

    deadline = now_ms() + (long long)listen_sec * 1000;
    i = 0;

    for (;;) {
        fd_set rfds;
        struct timeval tv;
        long long remain = deadline - now_ms();
        int pr;

        /* 还有命令没发完就按间隔发送 */
        if (i < g_ncmds && remain > 0) {
            if (send_line(fd, g_cmds[i]) < 0) {
                fprintf(stderr, "#SEND-FAIL %s\n", g_cmds[i]);
                rc = 1;
                break;
            }
            printf("#SENT %s\n", g_cmds[i]);
            fflush(stdout);
            i++;
            if (i < g_ncmds) {
                remain = deadline - now_ms();
                if (remain > wait_ms)
                    remain = wait_ms;
                else if (remain < 0)
                    remain = 0;
                usleep((useconds_t)(remain * 1000));
                continue;
            }
        }
        if (remain <= 0)
            break;

        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        tv.tv_sec = (time_t)(remain / 1000);
        tv.tv_usec = (suseconds_t)((remain % 1000) * 1000);
        pr = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pr == 0)
            break;

        {
            ssize_t n = read(fd, inbuf + inlen, sizeof(inbuf) - inlen);
            size_t pos = 0;

            if (n <= 0) {
                printf("#EOF\n");
                break;
            }
            inlen += (size_t)n;

            while (pos < inlen) {
                if (dl_fp) {
                    long long need = dl_size - dl_got;
                    size_t avail = inlen - pos;
                    size_t take = (size_t)((long long)avail < need ? (long long)avail : need);

                    if (take > 0) {
                        fwrite(inbuf + pos, 1, take, dl_fp);
                        dl_got += (long long)take;
                        pos += take;
                    }
                    if (dl_got >= dl_size) {
                        fclose(dl_fp);
                        dl_fp = NULL;
                        printf("#FILE-SAVED %s/%s %lld\n", DL_DIR, dl_name, dl_got);
                        fflush(stdout);
                    } else {
                        break;
                    }
                } else {
                    char *nl = (char *)memchr(inbuf + pos, '\n', inlen - pos);
                    char line[ROOM_LINE_MAX + 8];
                    size_t len;

                    if (!nl)
                        break;
                    len = (size_t)(nl - (inbuf + pos));
                    if (len > sizeof(line) - 1)
                        len = sizeof(line) - 1;
                    memcpy(line, inbuf + pos, len);
                    line[len] = '\0';
                    while (len > 0 && line[len - 1] == '\r')
                        line[--len] = '\0';
                    pos = (size_t)(nl - inbuf) + 1;

                    if (strncmp(line, "FILE ", 5) == 0) {
                        char name[256];
                        long long size = 0;
                        if (sscanf(line + 5, "%255s %lld", name, &size) == 2) {
                            char path[512];
                            mkdir(DL_DIR, 0755);
                            snprintf(path, sizeof(path), "%s/%s", DL_DIR, name);
                            dl_fp = fopen(path, "wb");
                            if (dl_fp) {
                                snprintf(dl_name, sizeof(dl_name), "%s", name);
                                dl_size = size;
                                dl_got = 0;
                            }
                        }
                    }
                    printf("%s\n", line);
                    fflush(stdout);
                }
            }
            if (pos > 0) {
                memmove(inbuf, inbuf + pos, inlen - pos);
                inlen -= pos;
            }
        }
    }

    if (dl_fp)
        fclose(dl_fp);
    send_line(fd, "QUIT");
    close(fd);
    printf("#DONE\n");
    return rc;
}
