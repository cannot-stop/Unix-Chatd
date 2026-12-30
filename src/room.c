/*
 * room.c : 聊天室核心业务（共享内存 + 进程间互斥锁）
 *
 * [F18] 多模块结合：聊天室是各模式共用的业务模块
 * [F07] 互斥锁   ：pthread_mutex_lock 保护房间状态
 * [F14] 互斥机制 ：广播/登录/下线都在临界区内完成，杜绝竞态
 * [F13] 线程安全 ：同一份代码被多个线程、多个进程并发调用
 * [F12] 心跳     ：room_heartbeat() 周期性推送
 */
#include "room.h"
#include <sys/mman.h>
#include <strings.h>
#include <ctype.h>

typedef struct {
    int          in_use;
    int          pid;            /* 拥有该连接的进程 */
    int          logged;         /* 是否已 LOGIN */
    unsigned int head, tail;     /* 出站环形缓冲游标（单调递增） */
    unsigned long long dropped;  /* 因缓冲满而丢弃的字节数 */
    unsigned long long sent;     /* 已取走的字节数 */
    char         nick[ROOM_NICK_MAX];
    char         ring[ROOM_RING_SZ];
} shm_client_t;

struct room {
    pthread_mutex_t   lock;      /* 进程间共享 + 健壮互斥锁 */
    int               magic;
    int               max_clients;
    int               active;
    unsigned long long total_msg;
    unsigned long long total_bytes;
    long long         start_ms;
    int               hb_seq;
    char              mode[24];
    char              file_dir[256];
    shm_client_t      clients[ROOM_MAX_CLIENTS];
};

#define ROOM_MAGIC 0x55434854   /* 'UCHT' */

/* ---------------- 加锁封装：处理持有者崩溃的情况 ---------------- */
static void room_lock(room_t *r)
{
    int rc = pthread_mutex_lock(&r->lock);
    if (rc == EOWNERDEAD) {
        /* 上一个持锁进程异常退出，恢复一致性后继续使用 */
        pthread_mutex_consistent(&r->lock);
        LOGW(F_07, "mutex owner died, consistency recovered (EOWNERDEAD)");
    }
}

static void room_unlock(room_t *r)
{
    pthread_mutex_unlock(&r->lock);
}

room_t *room_create(int max_clients, const char *mode_name)
{
    room_t *r;
    pthread_mutexattr_t attr;
    int rc;

    /* 匿名共享内存：fork 之后子进程直接继承同一份内存 */
    r = (room_t *)mmap(NULL, sizeof(room_t), PROT_READ | PROT_WRITE,
                       MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (r == MAP_FAILED) {
        LOGE(F_18, "mmap shared memory failed: %s", strerror(errno));
        return NULL;
    }
    memset(r, 0, sizeof(*r));

    if (max_clients <= 0 || max_clients > ROOM_MAX_CLIENTS)
        max_clients = ROOM_MAX_CLIENTS;

    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
#ifdef PTHREAD_MUTEX_ROBUST
    pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
#endif
    rc = pthread_mutex_init(&r->lock, &attr);
    pthread_mutexattr_destroy(&attr);
    if (rc != 0) {
        LOGE(F_07, "pthread_mutex_init failed: %s", strerror(rc));
        munmap(r, sizeof(room_t));
        return NULL;
    }

    r->magic = ROOM_MAGIC;
    r->max_clients = max_clients;
    r->start_ms = now_ms();
    strncpy(r->mode, mode_name ? mode_name : "unknown", sizeof(r->mode) - 1);
    strncpy(r->file_dir, "shared", sizeof(r->file_dir) - 1);

    LOGI(F_18, "chat room shared state created: max_clients=%d mode=%s", max_clients, r->mode);
    return r;
}

void room_destroy(room_t *r)
{
    if (!r || r == MAP_FAILED)
        return;
    pthread_mutex_destroy(&r->lock);
    munmap(r, sizeof(room_t));
}

void room_set_file_dir(room_t *r, const char *dir)
{
    if (!r || !dir)
        return;
    room_lock(r);
    snprintf(r->file_dir, sizeof(r->file_dir), "%s", dir);
    room_unlock(r);
}

/* ================= 环形缓冲操作（调用者已持锁） ================= */
static size_t ring_space(const shm_client_t *c)
{
    size_t used = (size_t)(c->head - c->tail);
    return used >= ROOM_RING_SZ ? 0 : ROOM_RING_SZ - used;
}

static int ring_push_locked(shm_client_t *c, const char *data, size_t len)
{
    size_t i;

    if (!c->in_use)
        return -1;
    if (ring_space(c) < len) {
        c->dropped += len;
        return -1;
    }
    for (i = 0; i < len; i++)
        c->ring[(c->head + i) % ROOM_RING_SZ] = data[i];
    c->head += (unsigned int)len;
    return 0;
}

static int ring_push_str(shm_client_t *c, const char *s)
{
    return ring_push_locked(c, s, strlen(s));
}

/* ================= 校验 ================= */
static int nick_ok(const char *nick)
{
    size_t i, len;

    if (!nick)
        return 0;
    len = strlen(nick);
    if (len == 0 || len >= ROOM_NICK_MAX - 1)
        return 0;
    for (i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)nick[i];
        if (!isprint(ch) || ch == ' ')
            return 0;
    }
    return 1;
}

static int filename_ok(const char *name)
{
    size_t len;

    if (!name)
        return 0;
    len = strlen(name);
    if (len == 0 || len >= 128)
        return 0;
    if (strstr(name, ".."))
        return 0;
    if (strchr(name, '/') || strchr(name, '\\'))
        return 0;
    if (name[0] == '.')
        return 0;
    return 1;
}

static int nick_taken(room_t *r, const char *nick, int self_slot)
{
    int i;

    for (i = 0; i < r->max_clients; i++) {
        if (i == self_slot || !r->clients[i].in_use || !r->clients[i].logged)
            continue;
        if (strcmp(r->clients[i].nick, nick) == 0)
            return 1;
    }
    return 0;
}

/* ================= 广播 / 用户列表（调用者已持锁） ================= */
/* except_slot < 0 表示发给所有已登录用户（含发消息者本人） */
static int broadcast_locked(room_t *r, int except_slot, const char *msg)
{
    int i, cnt = 0, sent = 0;
    size_t len = strlen(msg);

    for (i = 0; i < r->max_clients; i++) {
        shm_client_t *c = &r->clients[i];
        if (i == except_slot || !c->in_use || !c->logged)
            continue;
        cnt++;
        if (ring_push_locked(c, msg, len) == 0)
            sent++;
    }
    return sent > 0 ? sent : (cnt == 0 ? 0 : 1);
}

static void reply_userlist_locked(room_t *r, shm_client_t *me)
{
    char buf[ROOM_RING_SZ / 2];
    size_t off;
    int i, n = 0;

    /* 第一遍先数人数，第二遍再拼字符串，避免长度算错 */
    for (i = 0; i < r->max_clients; i++) {
        if (r->clients[i].in_use && r->clients[i].logged)
            n++;
    }
    off = (size_t)snprintf(buf, sizeof(buf), "USERLIST %d", n);
    for (i = 0; i < r->max_clients; i++) {
        shm_client_t *c = &r->clients[i];
        size_t nl;

        if (!c->in_use || !c->logged)
            continue;
        nl = strlen(c->nick);
        if (off + nl + 2 >= sizeof(buf))
            break;
        buf[off++] = ' ';
        memcpy(buf + off, c->nick, nl);
        off += nl;
    }
    buf[off++] = '\n';
    buf[off] = '\0';
    ring_push_locked(me, buf, off);
}

/* ================= 连接槽位管理 ================= */
int room_alloc_client(room_t *r, int owner_pid)
{
    int i, slot = -1;

    room_lock(r);
    for (i = 0; i < r->max_clients; i++) {
        if (!r->clients[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot >= 0) {
        memcpy(r->clients[slot].nick, "", 1);
        r->clients[slot].head = 0;
        r->clients[slot].tail = 0;
        r->clients[slot].dropped = 0;
        r->clients[slot].sent = 0;
        r->clients[slot].logged = 0;
        r->clients[slot].pid = owner_pid;
        r->clients[slot].in_use = 1;
        r->active++;
    }
    room_unlock(r);
    return slot;
}

void room_free_client(room_t *r, int slot)
{
    if (!r || slot < 0 || slot >= r->max_clients)
        return;
    room_lock(r);
    if (r->clients[slot].in_use) {
        r->clients[slot].in_use = 0;
        r->clients[slot].logged = 0;
        r->clients[slot].nick[0] = '\0';
        if (r->active > 0)
            r->active--;
    }
    room_unlock(r);
}

int room_push_text(room_t *r, int slot, const char *text)
{
    int rc;

    if (!r || slot < 0 || slot >= r->max_clients || !text)
        return -1;
    room_lock(r);
    rc = ring_push_locked(&r->clients[slot], text, strlen(text));
    room_unlock(r);
    return rc;
}

size_t room_drain(room_t *r, int slot, char *buf, size_t bufsz)
{
    shm_client_t *c;
    size_t avail, n, i;

    if (!r || slot < 0 || slot >= r->max_clients || !buf || bufsz == 0)
        return 0;

    room_lock(r);
    c = &r->clients[slot];
    if (!c->in_use) {
        room_unlock(r);
        return 0;
    }
    avail = (size_t)(c->head - c->tail);
    n = avail < bufsz ? avail : bufsz;
    for (i = 0; i < n; i++)
        buf[i] = c->ring[(c->tail + i) % ROOM_RING_SZ];
    c->tail += (unsigned int)n;
    c->sent += n;
    room_unlock(r);
    return n;
}

/* ================= 业务主入口：处理一行命令 ================= */
static void help_text(shm_client_t *me)
{
    static const char *txt =
        "SYS ================ supported commands ================\n"
        "SYS LOGIN <nick>      log in to the chat room\n"
        "SYS SAY <text>        broadcast a message to everyone\n"
        "SYS LIST              list online users\n"
        "SYS WHOAMI            show your session info\n"
        "SYS STATS             show server statistics\n"
        "SYS PING <token>      heartbeat probe (sync/async test)\n"
        "SYS DL <file>         download from shared/ (sendfile zero-copy)\n"
        "SYS DLC <file>        same but read/write copy (for comparison)\n"
        "SYS HELP              show this help\n"
        "SYS QUIT              quit\n"
        "SYS ====================================================\n";
    ring_push_str(me, txt);
}

int room_handle_line(room_t *r, int slot, const char *line, room_action_t *act)
{
    char buf[ROOM_LINE_MAX];
    char out[ROOM_LINE_MAX + 256];
    char *arg, *cmd;
    shm_client_t *me;
    int rc = 0;

    memset(act, 0, sizeof(*act));
    if (!r || slot < 0 || slot >= r->max_clients || !line)
        return -1;

    snprintf(buf, sizeof(buf), "%s", line);
    cmd = buf;
    arg = strchr(buf, ' ');
    if (arg) {
        *arg++ = '\0';
        while (*arg == ' ')
            arg++;
    } else {
        arg = buf + strlen(buf);
    }

    room_lock(r);
    me = &r->clients[slot];
    if (!me->in_use) {
        room_unlock(r);
        return -1;
    }

    if (strcasecmp(cmd, "LOGIN") == 0) {
        if (me->logged) {
            snprintf(out, sizeof(out), "ERR already logged in as %s\n", me->nick);
            ring_push_str(me, out);
        } else if (!nick_ok(arg)) {
            ring_push_str(me, "ERR invalid nick (1-30 printable chars, no spaces)\n");
        } else if (nick_taken(r, arg, slot)) {
            ring_push_str(me, "ERR nick already taken, please choose another\n");
        } else {
            snprintf(me->nick, sizeof(me->nick), "%s", arg);
            me->logged = 1;
            snprintf(out, sizeof(out), "SYS %s joined the chat room\n", me->nick);
            broadcast_locked(r, slot, out);
            snprintf(out, sizeof(out), "OK LOGIN %s\n", me->nick);
            ring_push_str(me, out);
            reply_userlist_locked(r, me);
            LOGI(F_18, "user %s logged in (slot=%d pid=%d)", me->nick, slot, me->pid);
        }
    } else if (strcasecmp(cmd, "SAY") == 0) {
        if (!me->logged) {
            ring_push_str(me, "ERR please LOGIN <nick> first\n");
        } else if (arg[0] == '\0') {
            ring_push_str(me, "ERR SAY needs a message body\n");
        } else {
            snprintf(out, sizeof(out), "MSG %s %s\n", me->nick, arg);
            broadcast_locked(r, -1, out);   /* 包含自己，客户端无需本地回显 */
            r->total_msg++;
            r->total_bytes += strlen(out);
        }
    } else if (strcasecmp(cmd, "LIST") == 0) {
        if (!me->logged)
            ring_push_str(me, "ERR please LOGIN <nick> first\n");
        else
            reply_userlist_locked(r, me);
    } else if (strcasecmp(cmd, "WHOAMI") == 0) {
        snprintf(out, sizeof(out), "OK WHOAMI nick=%s slot=%d pid=%d logged=%s\n",
                 me->logged ? me->nick : "(not logged in)", slot, (int)getpid(),
                 me->logged ? "yes" : "no");
        ring_push_str(me, out);
    } else if (strcasecmp(cmd, "STATS") == 0) {
        long long up = now_ms() - r->start_ms;
        snprintf(out, sizeof(out),
                 "STATS clients=%d msg=%llu bytes=%llu uptime=%lldms mode=%s\n",
                 r->active, r->total_msg, r->total_bytes, up, r->mode);
        ring_push_str(me, out);
    } else if (strcasecmp(cmd, "PING") == 0) {
        snprintf(out, sizeof(out), "PONG %s\n", arg[0] ? arg : "0");
        ring_push_str(me, out);
    } else if (strcasecmp(cmd, "DL") == 0 || strcasecmp(cmd, "DLC") == 0) {
        int is_copy = (strcasecmp(cmd, "DLC") == 0);
        char path[512];
        struct stat st;

        if (!me->logged) {
            ring_push_str(me, "ERR please LOGIN <nick> first\n");
        } else if (!filename_ok(arg)) {
            ring_push_str(me, "ERR invalid file name (no / \\ .. and must not start with .)\n");
        } else {
            snprintf(path, sizeof(path), "%s/%s", r->file_dir, arg);
            if (stat(path, &st) < 0) {
                snprintf(out, sizeof(out), "ERR file not found: %s\n", arg);
                ring_push_str(me, out);
            } else if (!S_ISREG(st.st_mode)) {
                snprintf(out, sizeof(out), "ERR not a regular file: %s\n", arg);
                ring_push_str(me, out);
            } else if (st.st_size > ROOM_FILE_MAX) {
                ring_push_str(me, "ERR file too large (limit 512MB)\n");
            } else {
                /* 先发一行文件头，再让 I/O 层用 sendfile 或普通拷贝发数据 */
                snprintf(out, sizeof(out), "FILE %s %lld\n", arg, (long long)st.st_size);
                ring_push_str(me, out);
                act->has_file = 1;
                act->file_copy = is_copy;
                snprintf(act->file_path, sizeof(act->file_path), "%s", path);
                act->file_size = (long long)st.st_size;
                LOGI(is_copy ? F_05 : F_15,
                     "preparing to send %s to %s (%lld bytes, %s)",
                     me->nick, arg, (long long)st.st_size,
                     is_copy ? "read/write copy" : "sendfile zero-copy");
            }
        }
    } else if (strcasecmp(cmd, "HELP") == 0) {
        help_text(me);
    } else if (strcasecmp(cmd, "QUIT") == 0 || strcasecmp(cmd, "EXIT") == 0) {
        if (me->logged) {
            snprintf(out, sizeof(out), "SYS %s left the chat room\n", me->nick);
            broadcast_locked(r, slot, out);
            LOGI(F_18, "user %s logged out (slot=%d)", me->nick, slot);
        }
        ring_push_str(me, "OK BYE\n");
        act->disconnect = 1;
    } else {
        snprintf(out, sizeof(out), "ERR unknown command '%s', type HELP\n", cmd);
        ring_push_str(me, out);
        rc = 0;   /* 未知命令不算协议错误，保持连接 */
    }

    room_unlock(r);
    return rc;
}

/* ================= 心跳 [F12] ================= */
int room_heartbeat(room_t *r, int owner_pid)
{
    char out[96];
    int i, n = 0;
    long long up;

    if (!r)
        return 0;
    room_lock(r);
    up = now_ms() - r->start_ms;
    r->hb_seq++;
    for (i = 0; i < r->max_clients; i++) {
        shm_client_t *c = &r->clients[i];
        if (!c->in_use || !c->logged)
            continue;
        if (owner_pid > 0 && c->pid != owner_pid)
            continue;               /* 多进程模式下只推给自己名下的连接 */
        snprintf(out, sizeof(out), "HB %lld %d\n", up, r->hb_seq);
        if (ring_push_str(c, out) == 0)
            n++;
    }
    room_unlock(r);
    return n;
}

/* ================= 回收崩溃进程遗留的连接 ================= */
int room_reap_pid(room_t *r, int dead_pid)
{
    char out[96];
    int i, n = 0;

    if (!r)
        return 0;
    room_lock(r);
    for (i = 0; i < r->max_clients; i++) {
        shm_client_t *c = &r->clients[i];
        if (!c->in_use || c->pid != dead_pid)
            continue;
        if (c->logged) {
            snprintf(out, sizeof(out), "SYS %s went offline (owning process exited)\n", c->nick);
            broadcast_locked(r, i, out);
        }
        c->in_use = 0;
        c->logged = 0;
        c->nick[0] = '\0';
        if (r->active > 0)
            r->active--;
        n++;
    }
    room_unlock(r);
    if (n > 0)
        LOGW(F_03, "dead process %d: reaped %d stale connections", dead_pid, n);
    return n;
}

int room_online_count(room_t *r)
{
    int n;

    if (!r)
        return 0;
    room_lock(r);
    n = r->active;
    room_unlock(r);
    return n;
}

void room_slot_of(room_t *r, int slot, int *pid, const char **nick)
{
    if (!r || slot < 0 || slot >= r->max_clients) {
        if (pid)
            *pid = -1;
        if (nick)
            *nick = "";
        return;
    }
    room_lock(r);
    if (pid)
        *pid = r->clients[slot].pid;
    if (nick)
        *nick = r->clients[slot].nick;
    room_unlock(r);
}

long long room_msg_count(room_t *r)
{
    long long n;

    if (!r)
        return 0;
    room_lock(r);
    n = (long long)r->total_msg;
    room_unlock(r);
    return n;
}
