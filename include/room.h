/*
 * room.h : 聊天室共享状态（放在 MAP_SHARED 匿名共享内存里）
 *
 * 设计要点：
 *   1. 所有模式（thread / prefork / procpool / sync）共用同一份业务逻辑；
 *   2. 房间状态放在共享内存，fork 出来的子进程可以直接访问，
 *      因此多进程模式下不同进程里的用户仍能互相聊天；
 *   3. 用 PTHREAD_PROCESS_SHARED + PTHREAD_MUTEX_ROBUST 的互斥锁保护，
 *      子进程崩溃时不会把锁永久卡死；
 *   4. 每个客户端有一个"出站环形缓冲"，任何进程都可以往里面塞数据，
 *      拥有该连接的进程负责把数据写到 socket 上。
 */
#ifndef UC_ROOM_H
#define UC_ROOM_H

#include "common.h"

#define ROOM_MAX_CLIENTS 256
#define ROOM_NICK_MAX    32
#define ROOM_LINE_MAX    512     /* 单条命令最大长度 */
#define ROOM_RING_SZ     8192    /* 每个连接的出站环形缓冲大小 */
#define ROOM_FILE_MAX    (512LL * 1024 * 1024)   /* 单个文件上限 512MB */

/* room_handle_line 的输出控制块 */
typedef struct {
    int       disconnect;      /* 1 = 处理完后断开该连接 */
    int       has_file;        /* 1 = 需要给该连接发送文件 */
    int       file_copy;       /* 0 = sendfile 零拷贝；1 = read/write 普通拷贝 */
    char      file_path[512];
    long long file_size;
} room_action_t;

typedef struct room room_t;   /* 结构体定义在 room.c 内部，对外不透明 */

/* 创建一个共享内存区域并初始化（在 fork 之前调用，子进程直接继承指针） */
room_t *room_create(int max_clients, const char *mode_name);
void    room_destroy(room_t *r);

/* 设置文件共享目录（DL 命令从这里取文件） */
void room_set_file_dir(room_t *r, const char *dir);

/* 连接槽位管理 */
int  room_alloc_client(room_t *r, int owner_pid);   /* 成功返回 slot(>=0)，失败 -1 */
void room_free_client(room_t *r, int slot);

/* 处理一行客户端命令，返回 0 成功 / -1 协议错误 */
int  room_handle_line(room_t *r, int slot, const char *line, room_action_t *act);

/* 取走该连接待发送的数据，返回实际字节数 */
size_t room_drain(room_t *r, int slot, char *buf, size_t bufsz);

/* 向该连接追加一段文本（内部使用，日志/心跳也用它） */
int  room_push_text(room_t *r, int slot, const char *text);

/* [F12] 心跳：给在线连接推送一条心跳消息。
   owner_pid <= 0 表示推给房间里的所有在线连接；否则只推给属于该进程的连接
   （多进程模式下每个 worker 只管自己名下的连接，避免重复推送）。 */
int  room_heartbeat(room_t *r, int owner_pid);

/* 回收某个进程退出后遗留的连接 */
int  room_reap_pid(room_t *r, int dead_pid);

/* 统计信息 */
int  room_online_count(room_t *r);
void room_slot_of(room_t *r, int slot, int *pid, const char **nick);
long long room_msg_count(room_t *r);

#endif /* UC_ROOM_H */
