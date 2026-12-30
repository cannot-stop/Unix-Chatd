/*
 * chatclient.c : ncurses 图形界面聊天客户端
 *
 * [F11] 图形界面：ncurses 窗口 / 颜色 / 状态栏 / 滚动消息区 / 输入行 / 历史命令
 * [F04] 同步网络：客户端用 select 等待 + 阻塞 read/write
 * [F15] 文件下载：接收 FILE 头后用二进制方式落盘，并统计吞吐
 *
 * 按键说明：
 *   直接输入文字 + 回车        -> 发送 SAY
 *   /login 昵称  /nick 昵称    -> 登录
 *   /list /who /stats /ping    -> 查询
 *   /dl 文件名                 -> 服务器 sendfile 零拷贝发送文件
 *   /dlc 文件名                -> 服务器用 read/write 拷贝（性能对比）
 *   /help /quit                -> 帮助 / 退出
 *   ↑ ↓                        -> 历史命令
 *   Ctrl+C 或 Ctrl+D           -> 退出
 */
#include "common.h"
#include "room.h"
#include <sys/select.h>
#include <sys/stat.h>

#ifdef HAVE_NCURSES
#include <ncurses.h>
#include <locale.h>
#endif

#define DL_DIR "downloads"

typedef struct {
    int   fd;
    int   connected;
    char  host[64];
    int   port;
    char  nick[64];
    int   online;
    int   hb_seq;
    long long hb_up;
    long long ping_sent_ms;
    long long ping_rtt;
    int   msg_count;
    /* 接收缓冲 */
    char  inbuf[65536];
    size_t inlen;
    /* 下载状态 */
    int   dl_active;
    FILE *dl_fp;
    char  dl_name[256];
    long long dl_size, dl_got;
    long long dl_start_ms;
    int   quit_sent;
} client_t;

static client_t g_cli;

/* ==================== 界面相关 ==================== */
#ifdef HAVE_NCURSES

static WINDOW *g_wmsg;
static WINDOW *g_wbar;
static WINDOW *g_win;

#define CP_MSG   1
#define CP_SYS   2
#define CP_ERR   3
#define CP_OK    4
#define CP_BAR   5
#define CP_SELF  6

enum { COLOR_MSG = 0, COLOR_SYS, COLOR_ERR, COLOR_OK, COLOR_BAR, COLOR_SELF };

static void ui_init(void)
{
    setlocale(LC_ALL, "");
    initscr();
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    curs_set(1);

    if (has_colors()) {
        start_color();
#ifdef NCURSES_VERSION
        use_default_colors();
#endif
        init_pair(CP_MSG, COLOR_WHITE, -1);
        init_pair(CP_SYS, COLOR_YELLOW, -1);
        init_pair(CP_ERR, COLOR_RED, -1);
        init_pair(CP_OK, COLOR_GREEN, -1);
        init_pair(CP_BAR, COLOR_BLACK, COLOR_CYAN);
        init_pair(CP_SELF, COLOR_CYAN, -1);
    }
}

static void ui_layout(void)
{
    int h = LINES < 10 ? 10 : LINES;
    int w = COLS < 40 ? 40 : COLS;

    if (g_wmsg) { delwin(g_wmsg); delwin(g_wbar); delwin(g_win); }

    g_wmsg = newwin(h - 2, w, 0, 0);
    g_wbar = newwin(1, w, h - 2, 0);
    g_win  = newwin(1, w, h - 1, 0);

    scrollok(g_wmsg, TRUE);
    keypad(g_win, TRUE);
    nodelay(g_win, TRUE);

    if (has_colors()) {
        wbkgd(g_wmsg, COLOR_PAIR(CP_MSG));
        wbkgd(g_wbar, COLOR_PAIR(CP_BAR));
    }
    wrefresh(g_wmsg);
}

static void ui_msg(const char *text, int cp)
{
    if (has_colors())
        wattron(g_wmsg, COLOR_PAIR(cp));
    wprintw(g_wmsg, "%s\n", text);
    if (has_colors())
        wattroff(g_wmsg, COLOR_PAIR(cp));
    wrefresh(g_wmsg);
}

static void ui_status(const char *hint)
{
    char bar[512];
    size_t i;

    snprintf(bar, sizeof(bar),
             " nick:%-10s server:%s:%-5d online:%-3d hb:%-4d msgs:%-4d %s",
             g_cli.nick[0] ? g_cli.nick : "(not logged in)",
             g_cli.host, g_cli.port, g_cli.online, g_cli.hb_seq,
             g_cli.msg_count, hint ? hint : "");
    for (i = strlen(bar); i < (size_t)COLS && i + 1 < sizeof(bar); i++)
        bar[i] = ' ';
    if (COLS < (int)sizeof(bar))
        bar[COLS] = '\0';
    else
        bar[sizeof(bar) - 1] = '\0';
    mvwprintw(g_wbar, 0, 0, "%s", bar);
    wrefresh(g_wbar);
}

static void ui_input(const char *line)
{
    /* 主循环每 20ms 调一次，内容没变就不重绘，避免闪烁 */
    static char last[ROOM_LINE_MAX + 32];

    if (strcmp(last, line) == 0)
        return;
    snprintf(last, sizeof(last), "%s", line);

    wmove(g_win, 0, 0);
    wclrtoeol(g_win);
    wprintw(g_win, "%s", line);
    wrefresh(g_win);
}

#else /* 没有 ncurses 时退化为纯文本界面 */

static void ui_init(void) { }
static void ui_layout(void) { }
static void ui_msg(const char *text, int cp) { (void)cp; printf("%s\n", text); fflush(stdout); }
static void ui_status(const char *hint) { (void)hint; }
static void ui_input(const char *line) { printf("%s", line); fflush(stdout); }

#define CP_MSG  0
#define CP_SYS  0
#define CP_ERR  0
#define CP_OK   0
#define CP_SELF 0

#endif

/* ==================== 网络 ==================== */
static void net_send_line(const char *line)
{
    char buf[ROOM_LINE_MAX + 8];
    int len;

    if (!g_cli.connected)
        return;
    len = snprintf(buf, sizeof(buf), "%s\n", line);
    /* 写操作短暂切回阻塞模式，保证一条命令完整写出去 */
    set_blocking(g_cli.fd);
    if (write_all(g_cli.fd, buf, (size_t)len) != len) {
        ui_msg("*** send failed, connection closed", CP_ERR);
        g_cli.connected = 0;
    }
    set_nonblocking(g_cli.fd);
}

static void cmd_help(void)
{
    ui_msg("---- client commands ----", CP_SYS);
    ui_msg("type text + Enter     : send a chat message (SAY)", CP_SYS);
    ui_msg("/login <nick> or /nick: log in", CP_SYS);
    ui_msg("/list /who /stats     : online list / my info / server stats", CP_SYS);
    ui_msg("/ping                 : measure round-trip latency", CP_SYS);
    ui_msg("/dl <file>            : download from shared/ (sendfile zero-copy)", CP_SYS);
    ui_msg("/dlc <file>           : same, but read/write copy (comparison)", CP_SYS);
    ui_msg("/help /quit           : help / quit", CP_SYS);
}

static void cmd_submit(const char *line)
{
    char cmd[ROOM_LINE_MAX + 8];

    if (line[0] == '/') {
        const char *p = line + 1;
        if (strncmp(p, "login ", 6) == 0 || strncmp(p, "nick ", 5) == 0) {
            const char *nick = strchr(p, ' ');
            nick = nick ? nick + 1 : "";
            snprintf(cmd, sizeof(cmd), "LOGIN %s", nick);
            snprintf(g_cli.nick, sizeof(g_cli.nick), "%s", nick);
            net_send_line(cmd);
        } else if (strcmp(p, "list") == 0) {
            net_send_line("LIST");
        } else if (strcmp(p, "who") == 0) {
            net_send_line("WHOAMI");
        } else if (strcmp(p, "stats") == 0) {
            net_send_line("STATS");
        } else if (strcmp(p, "ping") == 0) {
            char tok[64];
            g_cli.ping_sent_ms = now_ms();
            snprintf(tok, sizeof(tok), "PING %lld", g_cli.ping_sent_ms);
            net_send_line(tok);
        } else if (strncmp(p, "dl ", 3) == 0) {
            snprintf(cmd, sizeof(cmd), "DL %s", p + 3);
            net_send_line(cmd);
        } else if (strncmp(p, "dlc ", 4) == 0) {
            snprintf(cmd, sizeof(cmd), "DLC %s", p + 4);
            net_send_line(cmd);
        } else if (strcmp(p, "help") == 0 || strcmp(p, "?") == 0) {
            cmd_help();
        } else if (strcmp(p, "quit") == 0 || strcmp(p, "exit") == 0) {
            net_send_line("QUIT");
            g_cli.quit_sent = 1;
        } else {
            ui_msg("*** unknown client command, type /help", CP_ERR);
        }
        return;
    }
    if (line[0] == '\0')
        return;
    snprintf(cmd, sizeof(cmd), "SAY %s", line);
    net_send_line(cmd);
}

/* ==================== 服务器响应解析 ==================== */
static void dl_begin(const char *name, long long size);

static void handle_line(char *line)
{
    if (strncmp(line, "MSG ", 4) == 0) {
        char shown[ROOM_LINE_MAX + 64];
        const char *nick = line + 4;
        const char *sp = strchr(nick, ' ');
        char nbuf[64];

        if (sp) {
            size_t nl = (size_t)(sp - nick);
            if (nl >= sizeof(nbuf))
                nl = sizeof(nbuf) - 1;
            memcpy(nbuf, nick, nl);
            nbuf[nl] = '\0';
            snprintf(shown, sizeof(shown), "[%s] %s", nbuf, sp + 1);
            ui_msg(shown, strcmp(nbuf, g_cli.nick) == 0 ? CP_SELF : CP_MSG);
        } else {
            ui_msg(line, CP_MSG);
        }
        g_cli.msg_count++;
    } else if (strncmp(line, "SYS ", 4) == 0) {
        char shown[ROOM_LINE_MAX + 16];
        snprintf(shown, sizeof(shown), "* %s", line + 4);
        ui_msg(shown, CP_SYS);
    } else if (strncmp(line, "OK ", 3) == 0) {
        char shown[ROOM_LINE_MAX + 16];
        snprintf(shown, sizeof(shown), "+ %s", line + 3);
        ui_msg(shown, CP_OK);
    } else if (strncmp(line, "ERR ", 4) == 0) {
        char shown[ROOM_LINE_MAX + 16];
        snprintf(shown, sizeof(shown), "! %s", line + 4);
        ui_msg(shown, CP_ERR);
    } else if (strncmp(line, "USERLIST ", 9) == 0) {
        const char *p = line + 9;
        int n = atoi(p);
        char shown[ROOM_LINE_MAX + 64];
        const char *sp = strchr(p, ' ');
        g_cli.online = n;
        snprintf(shown, sizeof(shown), "online users(%d): %s", n, sp ? sp + 1 : "");
        ui_msg(shown, CP_SYS);
    } else if (strncmp(line, "PONG ", 5) == 0) {
        char shown[ROOM_LINE_MAX + 64];
        g_cli.ping_rtt = now_ms() - g_cli.ping_sent_ms;
        snprintf(shown, sizeof(shown), "round-trip latency = %lld ms (token=%.400s)",
                 g_cli.ping_rtt, line + 5);
        ui_msg(shown, CP_OK);
    } else if (strncmp(line, "HB ", 3) == 0) {
        /* HB <uptime_ms> <seq> —— 服务器心跳，只更新状态栏 */
        sscanf(line + 3, "%lld %d", &g_cli.hb_up, &g_cli.hb_seq);
        ui_status("server heartbeat OK");
    } else if (strncmp(line, "STATS ", 6) == 0) {
        char shown[ROOM_LINE_MAX + 64];
        snprintf(shown, sizeof(shown), "server stats: %s", line + 6);
        ui_msg(shown, CP_SYS);
    } else if (strncmp(line, "FILE ", 5) == 0) {
        char name[256];
        long long size = 0;
        if (sscanf(line + 5, "%255s %lld", name, &size) == 2)
            dl_begin(name, size);
    } else if (line[0] != '\0') {
        ui_msg(line, CP_MSG);
    }
}

static void dl_begin(const char *name, long long size)
{
    char path[512];

    mkdir(DL_DIR, 0755);
    snprintf(path, sizeof(path), "%s/%s", DL_DIR, name);
    g_cli.dl_fp = fopen(path, "wb");
    if (!g_cli.dl_fp) {
        ui_msg("*** cannot create local file, download cancelled", CP_ERR);
        return;
    }
    g_cli.dl_active = 1;
    snprintf(g_cli.dl_name, sizeof(g_cli.dl_name), "%s", name);
    g_cli.dl_size = size;
    g_cli.dl_got = 0;
    g_cli.dl_start_ms = now_ms();

    {
        char msg[1024];
        snprintf(msg, sizeof(msg), "receiving %s (%lld bytes) -> %s", name, size, path);
        ui_msg(msg, CP_SYS);
    }
}

static void dl_finish(void)
{
    long long el = now_ms() - g_cli.dl_start_ms;
    char msg[384];
    double mbps = 0.0;

    if (g_cli.dl_fp) {
        fclose(g_cli.dl_fp);
        g_cli.dl_fp = NULL;
    }
    if (el <= 0)
        el = 1;
    mbps = ((double)g_cli.dl_got / (1024.0 * 1024.0)) / ((double)el / 1000.0);
    snprintf(msg, sizeof(msg), "download done: %s %lld bytes in %lldms (%.2f MB/s)",
             g_cli.dl_name, g_cli.dl_got, el, mbps);
    ui_msg(msg, CP_OK);
    g_cli.dl_active = 0;
}

static void net_read(void)
{
    for (;;) {
        ssize_t n;
        size_t pos = 0;
        size_t left;

        /* 缓冲已满（极端情况：服务器持续灌数据）先不读，等下一轮处理腾出空间 */
        if (g_cli.inlen >= sizeof(g_cli.inbuf))
            return;
        left = sizeof(g_cli.inbuf) - g_cli.inlen;
        n = read(g_cli.fd, g_cli.inbuf + g_cli.inlen, left);

        if (n > 0) {
            g_cli.inlen += (size_t)n;
        } else if (n == 0) {
            g_cli.connected = 0;
            ui_msg("*** server closed the connection", CP_ERR);
            return;
        } else {
            if (errno == EINTR)
                continue;
            return;     /* EAGAIN */
        }

        /* 处理缓冲：先处理正在下载的二进制数据，再按行解析 */
        while (pos < g_cli.inlen) {
            if (g_cli.dl_active) {
                long long need = g_cli.dl_size - g_cli.dl_got;
                size_t avail = g_cli.inlen - pos;
                size_t take = (size_t)((long long)avail < need ? (long long)avail : need);

                if (take > 0) {
                    fwrite(g_cli.inbuf + pos, 1, take, g_cli.dl_fp);
                    g_cli.dl_got += (long long)take;
                    pos += take;
                }
                if (g_cli.dl_got >= g_cli.dl_size) {
                    dl_finish();
                } else {
                    break;      /* 还要继续等数据 */
                }
            } else {
                char *nl = (char *)memchr(g_cli.inbuf + pos, '\n', g_cli.inlen - pos);
                char line[ROOM_LINE_MAX + 8];
                size_t len;

                if (!nl)
                    break;
                len = (size_t)(nl - (g_cli.inbuf + pos));
                if (len > sizeof(line) - 1)
                    len = sizeof(line) - 1;
                memcpy(line, g_cli.inbuf + pos, len);
                line[len] = '\0';
                while (len > 0 && line[len - 1] == '\r')
                    line[--len] = '\0';
                pos = (size_t)(nl - g_cli.inbuf) + 1;
                handle_line(line);
            }
        }
        if (pos > 0) {
            memmove(g_cli.inbuf, g_cli.inbuf + pos, g_cli.inlen - pos);
            g_cli.inlen -= pos;
        }
        if (n <= 0)
            break;
    }
}

/* ==================== 主循环 ==================== */
#define HIST_MAX 32

int main(int argc, char **argv)
{
    char host[64] = "127.0.0.1";
    int port = 9000;
    char nick[64] = "";
    char input[ROOM_LINE_MAX + 8];
    char hist[HIST_MAX][ROOM_LINE_MAX + 8];
    int hist_n = 0, hist_pos = -1;
    size_t input_len = 0;
    int i, quit = 0;

    memset(&g_cli, 0, sizeof(g_cli));
    g_cli.fd = -1;

    for (i = 1; i < argc; i++) {
        if ((!strcmp(argv[i], "-h") || !strcmp(argv[i], "--host")) && i + 1 < argc)
            snprintf(host, sizeof(host), "%s", argv[++i]);
        else if ((!strcmp(argv[i], "-p") || !strcmp(argv[i], "--port")) && i + 1 < argc)
            port = atoi(argv[++i]);
        else if ((!strcmp(argv[i], "-n") || !strcmp(argv[i], "--nick")) && i + 1 < argc)
            snprintf(nick, sizeof(nick), "%s", argv[++i]);
        else {
            fprintf(stderr, "usage: %s [-h host] [-p port] [-n nick]\n", argv[0]);
            return 2;
        }
    }

    log_init("chatclient", 0);
    signal(SIGPIPE, SIG_IGN);

    snprintf(g_cli.host, sizeof(g_cli.host), "%s", host);
    g_cli.port = port;
    snprintf(g_cli.nick, sizeof(g_cli.nick), "%s", nick);

    g_cli.fd = connect_to_server(host, port);
    if (g_cli.fd < 0) {
        fprintf(stderr, "connect %s:%d failed: %s\n", host, port, strerror(errno));
        return 1;
    }
    set_nonblocking(g_cli.fd);
    g_cli.connected = 1;

    ui_init();
    ui_layout();
    ui_status("connected");
    ui_msg("=== unix-chatd ncurses client ===", CP_SYS);
    ui_msg("type /help for commands; type a line and press Enter to chat", CP_SYS);

    if (g_cli.nick[0]) {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "LOGIN %s", g_cli.nick);
        net_send_line(cmd);
    } else {
        ui_msg("please type /login <nick> to join the chat room", CP_SYS);
    }

    input[0] = '\0';
    ui_input("> ");

    while (!quit) {
        fd_set rfds;
        struct timeval tv;
        int pr;

        FD_ZERO(&rfds);
        FD_SET(g_cli.fd, &rfds);
#ifndef HAVE_NCURSES
        FD_SET(STDIN_FILENO, &rfds);
#endif
        tv.tv_sec = 0;
        tv.tv_usec = 20000;    /* 20ms：既及时响应键盘，又不空转 */
        pr = select(g_cli.fd + 1, &rfds, NULL, NULL, &tv);

        if (pr > 0 && FD_ISSET(g_cli.fd, &rfds)) {
            net_read();
            if (!g_cli.connected)
                quit = 1;
        }
#ifndef HAVE_NCURSES
        if (pr > 0 && FD_ISSET(STDIN_FILENO, &rfds)) {
            ssize_t n;
            char kb[256];
            ssize_t k;

            n = read(STDIN_FILENO, kb, sizeof(kb));
            for (k = 0; k < n; k++) {
                if (kb[k] == '\n' || kb[k] == '\r') {
                    if (input_len > 0) {
                        int was_quit = (strcmp(input, "/quit") == 0 ||
                                        strcmp(input, "/exit") == 0);
                        cmd_submit(input);
                        input[0] = '\0';
                        input_len = 0;
                        if (was_quit)
                            quit = 1;
                    }
                    ui_input("\n> ");
                } else if (kb[k] == 127 || kb[k] == 8) {
                    if (input_len > 0)
                        input[--input_len] = '\0';
                } else if (kb[k] >= 32 || input_len + 1 < sizeof(input)) {
                    if (input_len + 1 < sizeof(input)) {
                        input[input_len++] = kb[k];
                        input[input_len] = '\0';
                    }
                }
            }
        }
#endif
        if (pr < 0 && errno != EINTR)
            break;

#ifdef HAVE_NCURSES
        {
            int ch;

            while ((ch = wgetch(g_win)) != ERR) {
                if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
                    if (input_len > 0)
                        input[--input_len] = '\0';
                } else if (ch == KEY_UP) {
                    if (hist_n > 0) {
                        if (hist_pos < 0)
                            hist_pos = hist_n - 1;
                        else if (hist_pos > 0)
                            hist_pos--;
                        snprintf(input, sizeof(input), "%.*s",
                                 (int)(sizeof(input) - 1), hist[hist_pos]);
                        input_len = strlen(input);
                    }
                } else if (ch == KEY_DOWN) {
                    if (hist_pos >= 0) {
                        hist_pos++;
                        if (hist_pos >= hist_n) {
                            hist_pos = -1;
                            input[0] = '\0';
                            input_len = 0;
                        } else {
                            snprintf(input, sizeof(input), "%.*s",
                                 (int)(sizeof(input) - 1), hist[hist_pos]);
                            input_len = strlen(input);
                        }
                    }
                } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
                    if (input_len > 0) {
                        int was_quit = (strcmp(input, "/quit") == 0 ||
                                        strcmp(input, "/exit") == 0);
                        /* 存历史 */
                        if (hist_n < HIST_MAX) {
                            snprintf(hist[hist_n], sizeof(hist[0]), "%s", input);
                            hist_n++;
                        } else {
                            memmove(hist[0], hist[1], sizeof(hist[0]) * (HIST_MAX - 1));
                            snprintf(hist[HIST_MAX - 1], sizeof(hist[0]), "%s", input);
                        }
                        hist_pos = -1;
                        cmd_submit(input);
                        input[0] = '\0';
                        input_len = 0;
                        if (was_quit)
                            quit = 1;
                    }
                } else if (ch == 4 || ch == 3) {   /* Ctrl+D / Ctrl+C */
                    quit = 1;
                } else if (ch >= 32 && ch < 127) {
                    if (input_len + 1 < sizeof(input)) {
                        input[input_len++] = (char)ch;
                        input[input_len] = '\0';
                    }
                }
            }
            {
                char shown[ROOM_LINE_MAX + 16];
                snprintf(shown, sizeof(shown), "> %s", input);
                ui_input(shown);
            }
        }
#else
        (void)hist_pos;
        (void)hist_n;
        (void)hist;
#endif
    }

    if (g_cli.connected && !g_cli.quit_sent) {
        net_send_line("QUIT");
        usleep(50000);
    }
#ifdef HAVE_NCURSES
    endwin();
#endif
    if (g_cli.fd >= 0)
        close(g_cli.fd);
    printf("bye. received %d messages.\n", g_cli.msg_count);
    return 0;
}
