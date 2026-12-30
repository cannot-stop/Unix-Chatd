# unix-chatd —— 基于 epoll 与进程池的高并发聊天室服务器

> 《UNIX 操作系统基础》课程期末综合项目
>
> 题目：**高并发聊天室服务器系统（epoll + 线程池 + 进程池 + 连接池 + ncurses 客户端）**
>
> 用一个可执行文件、四种运行模式，覆盖《自查表》全部 18 项技术要求（及格 / 中 / 良 / 优 每一级都 ≥ 2 项）。

---

## 1. 一图看懂整体架构

```
                      ┌──────────────────────────────────────────────┐
   聊天客户端(ch08)    │                 chatserver                    │
  ┌────────────┐      │                                              │
  │ chatclient │◄────►│  ┌─────────────── master / I/O 线程 ────────┐  │
  │  (ncurses) │      │  │  ① epoll_wait  事件驱动（非阻塞 I/O）      │  │
  └────────────┘      │  │  ② accept4 接入 → 连接池借 conn 对象       │  │
  ┌────────────┐      │  │  ③ read 切行 → 交给线程池工作线程          │  │
  │ chatbatch  │◄────►│  │  ④ write / sendfile 零拷贝回写            │  │
  │  (自动化)  │      │  └───────────────┬───────────────────────────┘  │
  └────────────┘      │                  │ 任务队列(锁+条件变量)      │
  ┌────────────┐      │  ┌───────────────▼───────────────────────────┐  │
  │  loadtest  │◄────►│  │  线程池 worker × N（只算不发 I/O）         │  │
  │  (压测)    │      │  └───────────────┬───────────────────────────┘  │
  └────────────┘      │                  │                              │
                      │  ┌───────────────▼───────────────────────────┐  │
                      │  │  聊天室 room（MAP_SHARED 共享内存）        │  │
                      │  │  进程间互斥锁 + 每连接出站环形缓冲         │  │
                      │  └───────────────────────────────────────────┘  │
                      └──────────────────────────────────────────────┘
                                    ▲ 多进程模式下由 fork 共享
                     ┌──────────────┴───────────────┐
                     │ prefork worker × N（各自 accept）│
                     │ procpool worker × N（master派发fd）│
                     └──────────────────────────────┘
```

数据通路的关键设计：**工作线程不碰 socket**。工作线程算完把结果写进共享内存里该连接的"出站环形缓冲"，
再通过 `eventfd` 唤醒 I/O 线程去真正 `write` / `sendfile`。这样：

* 同一个 socket 永远不会被两个线程同时读写，天然无竞态；
* 多进程模式下，A 进程想给 B 进程里的用户发消息，只要往 B 共享内存里的环形缓冲写数据即可，
  B 进程的 I/O 线程会把它发出去——**跨进程广播因此是真实可用的**。

---

## 2. 目录结构

```
unix-chatd/
├── Makefile                     编译脚本（自动探测 ncurses）
├── README.md                    本文件
├── include/
│   ├── common.h                 特性标签 F01~F18、日志、网络工具声明
│   ├── room.h                   聊天室共享内存接口
│   ├── conn_pool.h              连接池接口
│   ├── thread_pool.h            线程池接口
│   └── epoll_core.h             epoll 异步 I/O 核心接口
├── src/
│   ├── common.c                 日志、时间、套接字工具、SCM_RIGHTS 传 fd
│   ├── room.c                   ★ 聊天室业务核心（共享内存 + 进程间锁）
│   ├── conn_pool.c              ★ 连接池（预分配 + 条件变量等待）
│   ├── thread_pool.c            ★ 线程池（任务队列 + 工作线程）
│   ├── epoll_core.c             ★ epoll 事件循环、sendfile 零拷贝
│   ├── mode_thread.c            模式1：单进程 epoll + 线程池
│   ├── mode_sync.c              模式2：阻塞同步网络 + 一连接一线程
│   ├── mode_prefork.c           模式3：prefork 预派生子进程
│   ├── mode_procpool.c          模式4：进程池（SCM_RIGHTS 派发 fd）
│   ├── main.c                   参数解析与模式分发
│   ├── chatclient.c             ★ ncurses 图形界面客户端
│   ├── chatbatch.c              批处理客户端（自动化测试用）
│   └── loadtest.c               并发压测 / 延迟测量工具
├── test/
│   ├── test.sh                  一键自动化测试（四种模式 + 压测，90 项断言）
│   ├── test_gui.sh              用伪终端验证 ncurses 客户端
│   └── demo_evidence.sh         采集演示素材（压测/零拷贝/容错/派发日志）
├── shared/                      文件下载目录（DL 命令从这里取文件）
├── downloads/                   客户端下载落地目录（运行时自动创建）
└── docs/
    ├── 验证记录.md               ← 真机编译与测试的真实输出（可作证据）
    ├── 自评表填写指南.md         ← 对照自查表逐项填写
    └── 视频录制分镜.md           ← 视频录制的分镜脚本与时间点
```

---

## 3. 编译

环境：Ubuntu 18.04 / 20.04 / 22.04 / 24.04 均可。

```bash
# 依赖（Ubuntu 上装一次就行）
sudo apt update
sudo apt install -y build-essential gcc make libncurses-dev

# 编译
cd unix-chatd
make
```

成功后会生成：

| 文件 | 说明 |
|---|---|
| `bin/chatserver` | 服务端（四种模式） |
| `bin/chatclient` | ncurses 图形界面客户端 |
| `bin/chatbatch` | 批处理客户端（测试用） |
| `bin/loadtest` | 并发压测工具 |

> 若系统没有安装 `libncurses-dev`，`chatclient` 会自动退化成纯文本界面（Makefile 里有探测逻辑），
> 其余程序不受影响。想拿 `[F11] 图形界面` 这一项，请务必安装 `libncurses-dev`。

---

## 4. 服务端四种运行模式

```bash
./bin/chatserver --mode=thread  --port 9000 --threads 4 --pool 128   # 默认
./bin/chatserver --mode=sync    --port 9000 --pool 128
./bin/chatserver --mode=prefork --port 9000 --workers 4 --threads 2
./bin/chatserver --mode=procpool --port 9000 --workers 4 --threads 2
```

| 模式 | 进程/线程模型 | 网络模型 | 重点展示的特性 |
|---|---|---|---|
| `thread` | 1 进程 + 1 I/O 线程 + N 工作线程 | 非阻塞 + epoll（异步） | F02 F05 F06 F07 F08 F09 F12 F15 F16 F18 |
| `sync` | 1 进程 + 每连接 1 线程 | 阻塞 read/write（同步） | F02 F04 F06 F07 F08 F12 F15 F18 |
| `prefork` | 1 主进程 + N 子进程（共享监听 fd） | 子进程内 epoll | F03 F17 F16 F02 F06 F09 |
| `procpool` | 1 主进程 accept + N worker（传 fd） | worker 内 epoll | F03 F10 F16 F02 F06 F09 |

### 命令行参数

| 参数 | 默认 | 说明 |
|---|---|---|
| `-M, --mode MODE` | `thread` | `thread` / `sync` / `prefork` / `procpool` |
| `-p, --port PORT` | 9000 | 监听端口 |
| `-i, --ip ADDR` | 0.0.0.0 | 监听地址 |
| `-t, --threads N` | 4 | 线程池工作线程数（0 = 只用 I/O 线程内联处理） |
| `-w, --workers N` | 4 | 子进程数量（prefork / 进程池） |
| `-c, --pool N` | 128 | 连接池容量（预分配的 conn 对象个数） |
| `-d, --delay MS` | 0 | **[F12]** 每个请求模拟处理延迟毫秒数 |
| `-H, --heartbeat MS` | 5000 | **[F12]** 心跳推送间隔，0 关闭 |
| `-m, --maxclients N` | 256 | 聊天室最大连接数 |
| `-f, --filedir DIR` | `shared` | `DL` 命令的文件来源目录 |
| `--list` | — | 打印 18 项特性覆盖清单后退出 |
| `-v, --verbose` | 关闭 | 输出 DEBUG 级日志（每条连接、每轮连接池/线程池统计） |
| `-q, --quiet` | 关闭 | 只输出错误日志 |

---

## 5. 客户端

### 5.1 ncurses 图形客户端 [F11]

```bash
./bin/chatclient -h 127.0.0.1 -p 9000 -n alice
```

界面分三块：**滚动消息区**（上）+ **状态栏**（中，青底，显示昵称/服务器/在线人数/心跳计数/消息数）
+ **输入行**（下）。消息按类型着色：自己发言=青色，他人发言=白色，系统通知=黄色，成功=绿色，错误=红色。

| 输入 | 作用 |
|---|---|
| 直接打字 + 回车 | 发送聊天消息（SAY） |
| `/login 昵称` 或 `/nick 昵称` | 登录 |
| `/list` | 查看在线用户 |
| `/who` | 查看自己的会话信息（slot / pid） |
| `/stats` | 查看服务器统计 |
| `/ping` | 测一次往返延迟（显示 RTT 毫秒数） |
| `/dl 文件名` | **下载文件（服务器用 sendfile 零拷贝发送）** |
| `/dlc 文件名` | 下载文件（服务器用 read/write 普通拷贝，用于性能对比） |
| `/help` | 客户端命令帮助 |
| `↑` `↓` | 历史命令 |
| `/quit` 或 Ctrl+D | 退出 |

下载的文件保存在 `downloads/` 目录，完成后会显示：`download done: xxx N bytes in Xms (Y MB/s)`。

### 5.2 批处理客户端（自动化测试）

```bash
./bin/chatbatch -h 127.0.0.1 -p 9000 -c "LOGIN alice" -c "SAY 你好" -l 1
```

按顺序发送每条 `-c` 命令，然后监听 `-l` 秒，把收到的内容原样打印到标准输出。

### 5.3 压测工具

```bash
./bin/loadtest -h 127.0.0.1 -p 9000 -c 50 -m 20 -i 50
# 50 个并发虚拟用户，每人发 20 条消息，间隔 50ms
```

输出示例：

```
==== load test done: total 1284 ms ====
sent=1000 echoes=1000 broadcasts_received=50100 errors=0
round-trip latency: min=1ms avg=2.35ms p95=6ms max=31ms
throughput: 778.8 messages/sec
```

---

## 6. 通信协议

客户端 → 服务端（一行一条命令，`\n` 结尾，UTF-8）：

| 命令 | 说明 |
|---|---|
| `LOGIN <昵称>` | 登录，昵称全局唯一 |
| `SAY <内容>` | 发言，广播给所有已登录用户（含自己） |
| `LIST` | 请求在线用户列表 |
| `WHOAMI` | 查询自己的会话信息 |
| `STATS` | 查询服务器统计 |
| `PING <标记>` | 心跳探测，服务端原样回 `PONG <标记>` |
| `DL <文件名>` | 下载 `shared/` 下的文件，**sendfile 零拷贝** |
| `DLC <文件名>` | 同上，但用 read/write 普通拷贝（对比用） |
| `HELP` | 帮助 |
| `QUIT` | 退出 |

服务端 → 客户端：

| 响应 | 说明 |
|---|---|
| `OK <内容>` | 成功响应，如 `OK LOGIN alice` |
| `ERR <内容>` | 错误响应 |
| `MSG <昵称> <内容>` | 聊天消息 |
| `SYS <内容>` | 系统通知（进出聊天室等） |
| `USERLIST <n> <昵称...>` | 在线用户列表 |
| `PONG <标记>` | 心跳应答 |
| `HB <运行毫秒> <序号>` | 服务端主动心跳 **[F12]** |
| `STATS <键值对>` | 服务器统计 |
| `FILE <文件名> <字节数>` | 文件头，**紧跟其后的是该长度的二进制数据** |

---

## 7. 《自查表》18 项特性对照

代码里每一处关键实现都有 `[F01] ~ [F18]` 标签注释，日志里也会直接打印标签，
用 `grep -rn "F15" src/` 就能定位所有相关代码。

| 序号 | 技术要求 | 等级 | 实现位置 | 怎么看到效果 |
|---|---|---|---|---|
| 1 | UNIX 系统下可编译运行 | 及格 | 全部；`Makefile` | `make` 无警告编译，Ubuntu 直接运行 |
| 2 | 代码中包含多线程部分 | 中 | `thread_pool.c` `pthread_create`；`mode_sync.c` 每连接一线程 | 启动日志"thread pool started: N worker threads ready" |
| 3 | 代码中包含多进程部分 | 中 | `mode_prefork.c` `mode_procpool.c` 的 `fork()` | 模式 `prefork` / `procpool`，`ps -ef` 能看到多个子进程 |
| 4 | 同步网络代码实现 | 中 | `mode_sync.c`：阻塞 `accept`/`read`/`write` + `poll` | `--mode=sync`，日志打印"sync network server started" |
| 5 | 异步网络代码实现 | 中 | `epoll_core.c`：非阻塞 socket + `epoll_wait` | `--mode=thread`，日志打印"async network ready" |
| 6 | 连接池功能实现 | 中 | `conn_pool.c`：预分配 N 个 conn，`acquire`/`release` | 启动日志"conn pool ready: 128 conn objects pre-allocated" |
| 7 | 使用锁（互斥锁等） | 中 | `conn_pool.c` `pthread_mutex_lock`；`room.c` 进程间互斥锁 | 日志统计里"conn_pool: capacity=128 in_use=… free=…" |
| 8 | 使用条件变量 | 中 | `conn_pool.c` `pthread_cond_timedwait/signal`；`thread_pool.c` `pthread_cond_wait` | 连接池满时日志"连接池已满，等待 …ms 超时" |
| 9 | 实现线程池 | 良 | `thread_pool.c`，`--threads N` | 日志"threads=4 queue=… running=… done=…" |
| 10 | 实现进程池 | 良 | `mode_procpool.c`，master `accept` 后 `sendmsg(SCM_RIGHTS)` 派发 fd | `--mode=procpool --workers 4`，日志"connection fd=… dispatched to worker pid=… via SCM_RIGHTS" |
| 11 | 图形界面（ncurses） | 良 | `chatclient.c`，窗口/颜色/状态栏/滚动/历史 | 运行 `./bin/chatclient` |
| 12 | 延时代码（模拟延迟、心跳） | 良 | `--delay MS` 在 `epoll_core.c` 工作任务里 `usleep`；`room_heartbeat()` 周期推送 `HB` | `--delay 50` 后压测延迟 ≥ 50ms；客户端状态栏心跳计数递增 |
| 13 | 连接池考虑同步机制（线程安全） | 良 | `conn_pool.c` 所有计数都在锁内更新；`pthread_mutexattr_setpshared` 让锁跨进程可用 | 压测后统计自洽：`release == acquire` |
| 14 | 连接池考虑互斥机制（避免竞态） | 良 | 一个 conn 对象同一时刻只被一个线程持有；环形缓冲读写全部在锁内；健壮互斥锁 `PTHREAD_MUTEX_ROBUST` | 多进程模式下 `kill -9` 一个 worker，主进程日志"dead process …: reaped … stale connections" |
| 15 | 使用 sendfile 实现零拷贝传输 | 优 | `epoll_core.c: core_send_file()`、`mode_sync.c: sync_send_file()` | `/dl 文件`，服务端日志"file transfer done: … method=sendfile() zero-copy"；`bash test/demo_evidence.sh` 第 2 节用 strace 统计系统调用次数对比 |
| 16 | 使用 epoll 实现高效 I/O 多路复用 | 优 | `epoll_core.c`: `epoll_create1/epoll_ctl/epoll_wait` | 所有非 sync 模式的日志都以 `[F16-epoll]` 打印 |
| 17 | 使用 prefork 模型（预派生子进程） | 优 | `mode_prefork.c`：主进程先 `fork` N 个 worker，共享监听 fd + `EPOLLEXCLUSIVE` | `--mode=prefork`，日志"prefork mode started: pre-forking 4 workers" |
| 18 | 多模块结合（线程池+聊天室+连接池） | 优 | `epoll_core.c` 把 epoll + 线程池 + 连接池 + 聊天室整合在一起 | `--mode=thread`，每 5 秒打印一次综合统计 |

**等级对照**：18 项全部实现 ⇒
及格 1 项（第 1 项）、中 7 项（第 2~8 项）、良 6 项（第 9~14 项）、优 4 项（第 15~18 项），
每一级都远超"至少 2 项"的要求，对应**优**档。

---

## 8. 自动化测试

```bash
bash test/test.sh          # 或者 make test
```

脚本会依次：

1. 用 `thread` / `sync` / `prefork` / `procpool` 四种模式各启动一次服务端；
2. 每种模式都验证：登录、自发自收、跨连接广播、4 个客户端并发发言全收齐、心跳、PING/PONG、
   WHOAMI/STATS/HELP、`DL` 文件下载（1MB 随机文件 + `cmp` 逐字节比对）、`DLC` 普通拷贝、
   非法输入（目录穿越文件名、未知命令）不崩溃、服务端日志含对应特性标签；
3. 最后跑 20 并发 ×5 条消息的压测，以及 `--delay 50` 的延迟验证。

输出形如：

```
======================================================
 unix-chatd automated test start
======================================================
  ---- 模式 thread (端口 19001) ----
    server started: mode=thread port=19001 pid=12345
    [PASS] login ok (OK LOGIN)
    [PASS] 消息回显给自己 (MSG)
    ...
======================================================
 result: PASS=103  FAIL=0
======================================================
```

---

## 9. 手工演示套路（录视频可直接照做）

```bash
# 终端1：启动服务端（epoll + 线程池 + 连接池，心跳 2 秒，模拟延迟 20ms）
./bin/chatserver --mode=thread --port 9000 --threads 4 --pool 128 --delay 20 --heartbeat 2000

# 终端2、3、4：启动三个图形客户端
./bin/chatclient -h 127.0.0.1 -p 9000 -n alice
./bin/chatclient -h 127.0.0.1 -p 9000 -n bob
./bin/chatclient -h 127.0.0.1 -p 9000 -n carol

# 在 alice 里打字发言，bob/carol 立即收到；状态栏"心跳"数字每 2 秒 +1

# 终端5：压测
./bin/loadtest -h 127.0.0.1 -p 9000 -c 30 -m 10 -i 20

# 文件零拷贝传输：先造一个大文件
head -c 52428800 /dev/urandom > shared/big.bin      # 50MB
# 客户端里输入： /dl big.bin      （sendfile 零拷贝）
#              /dlc big.bin     （read/write 普通拷贝，对照组）

# 零拷贝的硬证据：统计系统调用次数（一键跑完 4 组演示素材）
bash test/demo_evidence.sh
```

本机实测（50MB 文件，Ubuntu 24.04 / 内核 7.0）：

| 传输方式 | sendfile() | read() | write() | 说明 |
|---|---|---|---|---|
| `DL` sendfile 零拷贝 | **54** | 15 | 65 | 数据在内核态从文件页直达 socket，**用户态全程不碰数据** |
| `DLC` read/write 拷贝 | 0 | **815** | **866** | 50MB 被切成 64KB 块，在用户态缓冲与内核之间来回拷了 ~1600 次 |

> 注意：在**本地回环**上两者的传输耗时都很短（文件又在页缓存里），单纯比"MB/s"反而看不出差别
> （实测 sendfile 25ms / 普通拷贝 16ms，属于噪声）。零拷贝真正的价值是**省掉用户态的数据拷贝和系统调用**，
> 所以用上面系统调用次数的对比来证明才有说服力；在真实网卡 + 冷页缓存下，速度差距才会明显拉开。

---

## 10. 常见问题

**Q: 端口被占用？** 换端口 `--port 9001`，或 `ss -ltnp | grep 9000` 查占用进程。

**Q: 图形客户端花屏？** 终端窗口建议 ≥ 80×24；`resize` 后按 Ctrl+L 重新绘制。
若提示 ncurses 缺失，执行 `sudo apt install -y libncurses-dev` 后 `make clean && make`。

**Q: 多进程模式下用户互相看不到消息？** 这是设计重点，不应该发生：聊天室状态放在
`MAP_SHARED` 匿名共享内存里（`room.c`），fork 出的子进程共享同一块内存。
如果你改代码时把 `room_create` 移到 fork 之后就一定会出这个问题，请保持创建顺序。

**Q: `--threads 0` 是什么意思？** 不启用线程池，命令直接在 epoll 的 I/O 线程里处理，
相当于单线程事件循环，可用来对比线程池带来的并发收益。
