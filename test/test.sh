#!/usr/bin/env bash
# =====================================================================
# unix-chatd 自动化测试脚本
#   用法: bash test/test.sh          （先执行 make）
#   四种运行模式都会跑一遍基础用例，最后跑一次并发压测。
# =====================================================================
set -u
cd "$(dirname "$0")/.." || exit 1

BIN=./bin
TMP=$(mktemp -d /tmp/uc-test.XXXXXX)
PASS=0
FAIL=0
SRV_PID=""

ok()  { echo "    [PASS] $*"; PASS=$((PASS + 1)); }
bad() { echo "    [FAIL] $*"; FAIL=$((FAIL + 1)); }

# chk <说明> <文件> <正则>
chk() {
    if [ ! -f "$2" ]; then bad "$1 (文件不存在: $2)"; return; fi
    if grep -q -- "$3" "$2"; then ok "$1"; else bad "$1 (未匹配 '$3')"; fi
}

wait_port() {
    local p=$1 i
    for i in $(seq 1 60); do
        if (exec 3<>"/dev/tcp/127.0.0.1/$p") 2>/dev/null; then
            exec 3<&- 3>&- 2>/dev/null
            return 0
        fi
        sleep 0.1
    done
    return 1
}

start_server() {
    local mode=$1 port=$2
    shift 2
    "$BIN/chatserver" --mode="$mode" --port="$port" "$@" >"$TMP/srv-$mode.log" 2>&1 &
    SRV_PID=$!
    if ! wait_port "$port"; then
        bad "模式 $mode 无法在端口 $port 启动（见 $TMP/srv-$mode.log）"
        tail -n 20 "$TMP/srv-$mode.log" 2>/dev/null
        return 1
    fi
    echo "    服务端已启动: mode=$mode port=$port pid=$SRV_PID"
    return 0
}

stop_server() {
    if [ -n "$SRV_PID" ] && kill -0 "$SRV_PID" 2>/dev/null; then
        kill -TERM "$SRV_PID" 2>/dev/null
        wait "$SRV_PID" 2>/dev/null
    fi
    SRV_PID=""
}

# ---------------------------------------------------------------------
# 通用用例（对每一种服务端模式都跑一遍）
# ---------------------------------------------------------------------
run_case() {
    local mode=$1 port=$2
    echo "  ---- 模式 $mode (端口 $port) ----"

    start_server "$mode" "$port" --threads 2 --workers 4 --pool 64 --heartbeat 800 || return

    # 1. 登录 + 自发自收
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN alice" -c "SAY hello_unix" -l 1 >"$TMP/$mode-basic.txt" 2>&1
    chk "登录成功 (OK LOGIN)" "$TMP/$mode-basic.txt" "OK LOGIN alice"
    chk "消息回显给自己 (MSG)" "$TMP/$mode-basic.txt" "MSG alice hello_unix"
    chk "在线列表 (USERLIST)" "$TMP/$mode-basic.txt" "USERLIST 1 alice"

    # 2. 跨连接广播：bob 监听，alice 发言
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" -c "LOGIN bob" -l 3 >"$TMP/$mode-bob.txt" 2>&1 &
    local bobpid=$!
    sleep 0.5
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN alice" -c "SAY cross_talk" -l 1 >"$TMP/$mode-alice.txt" 2>&1
    wait "$bobpid"
    chk "消息广播给其他客户端" "$TMP/$mode-bob.txt" "MSG alice cross_talk"

    # 3. 多个连接分别发言，监听者应收齐（多进程模式下跨越不同 worker）
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" -c "LOGIN listener" -l 4 >"$TMP/$mode-listen.txt" 2>&1 &
    local lpid=$!
    sleep 0.5
    local i
    for i in 1 2 3 4; do
        "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
            -c "LOGIN u$i" -c "SAY from_u$i" -l 1 >"$TMP/$mode-s$i.txt" 2>&1 &
    done
    wait $lpid
    chk "监听者收到 u1 的消息" "$TMP/$mode-listen.txt" "MSG u1 from_u1"
    chk "监听者收到 u2 的消息" "$TMP/$mode-listen.txt" "MSG u2 from_u2"
    chk "监听者收到 u3 的消息" "$TMP/$mode-listen.txt" "MSG u3 from_u3"
    chk "监听者收到 u4 的消息" "$TMP/$mode-listen.txt" "MSG u4 from_u4"

    # 4. 心跳 [F12]
    chk "心跳消息 (HB)" "$TMP/$mode-listen.txt" "^HB "

    # 5. PING / PONG
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN pinger" -c "PING 12345" -l 1 >"$TMP/$mode-ping.txt" 2>&1
    chk "PING/PONG 探测" "$TMP/$mode-ping.txt" "PONG 12345"

    # 6. WHOAMI / STATS / HELP
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN checker" -c "WHOAMI" -c "STATS" -c "HELP" -l 1 >"$TMP/$mode-info.txt" 2>&1
    chk "WHOAMI 返回会话信息" "$TMP/$mode-info.txt" "OK WHOAMI nick=checker"
    chk "STATS 返回统计" "$TMP/$mode-info.txt" "STATS clients="
    chk "HELP 返回帮助" "$TMP/$mode-info.txt" "SAY <内容>"

    # 7. 文件下载：sendfile 零拷贝 [F15]
    rm -f downloads/test.bin
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN filer" -c "DL test.bin" -l 3 >"$TMP/$mode-dl.txt" 2>&1
    chk "收到 FILE 头" "$TMP/$mode-dl.txt" "FILE test.bin"
    if cmp -s shared/test.bin downloads/test.bin; then
        ok "sendfile 传输内容与源文件一致"
    else
        bad "sendfile 传输内容不一致"
    fi

    # 8. 文件下载：read/write 普通拷贝（对比用）
    rm -f downloads/test.bin
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN filer2" -c "DLC test.bin" -l 3 >"$TMP/$mode-dlc.txt" 2>&1
    if cmp -s shared/test.bin downloads/test.bin; then
        ok "read/write 拷贝传输内容一致"
    else
        bad "read/write 拷贝传输内容不一致"
    fi

    # 9. 非法输入不应导致崩溃
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN bad" -c "DL ../../etc/passwd" -c "SAY " -c "NOSUCHCMD" -l 1 \
        >"$TMP/$mode-bad.txt" 2>&1
    chk "拒绝非法文件名" "$TMP/$mode-bad.txt" "ERR 文件名非法"
    chk "未知命令有提示" "$TMP/$mode-bad.txt" "ERR 未知命令"
    if kill -0 "$SRV_PID" 2>/dev/null; then
        ok "异常输入后服务端仍然存活"
    else
        bad "异常输入后服务端崩溃"
    fi

    stop_server

    # 10. 服务端日志里应有的特性痕迹
    chk "服务端日志含 epoll" "$TMP/srv-$mode.log" "epoll"
    if [ "$mode" = "thread" ] || [ "$mode" = "prefork" ] || [ "$mode" = "procpool" ]; then
        chk "服务端日志含线程池" "$TMP/srv-$mode.log" "线程池"
    fi
    if [ "$mode" = "prefork" ]; then
        chk "服务端日志含 prefork 预派生" "$TMP/srv-$mode.log" "prefork"
    fi
    if [ "$mode" = "procpool" ]; then
        chk "服务端日志含进程池派发" "$TMP/srv-$mode.log" "worker"
    fi
    if [ "$mode" = "sync" ]; then
        chk "服务端日志含同步网络" "$TMP/srv-$mode.log" "同步网络"
    fi
}

# =====================================================================
echo "======================================================"
echo " unix-chatd 自动化测试开始"
echo "======================================================"

for f in "$BIN/chatserver" "$BIN/chatbatch" "$BIN/chatclient" "$BIN/loadtest"; do
    if [ ! -x "$f" ]; then
        echo "找不到可执行文件 $f ，请先执行 make"
        exit 1
    fi
done

mkdir -p shared downloads
if [ ! -f shared/test.bin ]; then
    head -c 1048576 /dev/urandom >shared/test.bin
    echo "已生成测试文件 shared/test.bin (1MB)"
fi

run_case thread 19001
run_case sync 19002
run_case prefork 19003
run_case procpool 19004

# ---------------------------------------------------------------------
# 并发压测
# ---------------------------------------------------------------------
echo "  ---- 并发压测 (epoll + 线程池 + 连接池) ----"
if start_server thread 19005 --threads 4 --pool 64 --heartbeat 0; then
    "$BIN/loadtest" -h 127.0.0.1 -p 19005 -c 20 -m 5 -i 20 >"$TMP/load.txt" 2>&1
    cat "$TMP/load.txt"
    chk "压测：没有错误" "$TMP/load.txt" "错误=0"
    chk "压测：收到全部回显" "$TMP/load.txt" "收到自己回显=100"
    if grep -q "服务端往返延迟" "$TMP/load.txt"; then
        ok "压测：输出了延迟统计"
    else
        bad "压测：缺少延迟统计"
    fi
    stop_server
fi

# ---------------------------------------------------------------------
echo "  ---- 模拟延迟 --delay 效果 [F12] ----"
if start_server thread 19006 --threads 4 --pool 32 --delay 50 --heartbeat 0; then
    "$BIN/loadtest" -h 127.0.0.1 -p 19006 -c 4 -m 3 -i 0 >"$TMP/load-delay.txt" 2>&1
    if grep -q "avg=" "$TMP/load-delay.txt"; then
        avg=$(sed -n 's/.*avg=\([0-9.]*\)ms.*/\1/p' "$TMP/load-delay.txt")
        echo "    模拟延迟 50ms 下实测平均往返: ${avg} ms"
        if [ -n "$avg" ] && [ "${avg%.*}" -ge 45 ]; then
            ok "模拟延迟生效（实测 >= 45ms）"
        else
            bad "模拟延迟未生效（实测 ${avg} ms）"
        fi
    else
        bad "模拟延迟测试没有输出延迟数据"
    fi
    stop_server
fi

# ---------------------------------------------------------------------
echo "======================================================"
echo " 测试结果: PASS=$PASS  FAIL=$FAIL"
echo " 日志目录: $TMP"
echo "======================================================"
if [ "$FAIL" -gt 0 ]; then
    exit 1
fi
exit 0
