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
    if [ ! -f "$2" ]; then bad "$1 (file not found: $2)"; return; fi
    if grep -q -- "$3" "$2"; then ok "$1"; else bad "$1 (no match for '$3')"; fi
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
        bad "mode $mode failed to start on port $port (see $TMP/srv-$mode.log)"
        tail -n 20 "$TMP/srv-$mode.log" 2>/dev/null
        return 1
    fi
    echo "    server started: mode=$mode port=$port pid=$SRV_PID"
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
    echo "  ---- mode $mode (port $port) ----"

    start_server "$mode" "$port" --threads 2 --workers 4 --pool 64 --heartbeat 800 || return

    # 1. 登录 + 自发自收
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN alice" -c "SAY hello_unix" -l 1 >"$TMP/$mode-basic.txt" 2>&1
    chk "login ok (OK LOGIN)" "$TMP/$mode-basic.txt" "OK LOGIN alice"
    chk "message echoed to sender (MSG)" "$TMP/$mode-basic.txt" "MSG alice hello_unix"
    chk "user list (USERLIST)" "$TMP/$mode-basic.txt" "USERLIST 1 alice"

    # 2. 跨连接广播：bob 监听，alice 发言
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" -c "LOGIN bob" -l 3 >"$TMP/$mode-bob.txt" 2>&1 &
    local bobpid=$!
    sleep 0.5
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN alice" -c "SAY cross_talk" -l 1 >"$TMP/$mode-alice.txt" 2>&1
    wait "$bobpid"
    chk "message broadcast to other clients" "$TMP/$mode-bob.txt" "MSG alice cross_talk"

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
    chk "listener received u1 message" "$TMP/$mode-listen.txt" "MSG u1 from_u1"
    chk "listener received u2 message" "$TMP/$mode-listen.txt" "MSG u2 from_u2"
    chk "listener received u3 message" "$TMP/$mode-listen.txt" "MSG u3 from_u3"
    chk "listener received u4 message" "$TMP/$mode-listen.txt" "MSG u4 from_u4"

    # 4. 心跳 [F12]
    chk "heartbeat message (HB)" "$TMP/$mode-listen.txt" "^HB "

    # 5. PING / PONG
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN pinger" -c "PING 12345" -l 1 >"$TMP/$mode-ping.txt" 2>&1
    chk "PING/PONG probe" "$TMP/$mode-ping.txt" "PONG 12345"

    # 6. WHOAMI / STATS / HELP
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN checker" -c "WHOAMI" -c "STATS" -c "HELP" -l 1 >"$TMP/$mode-info.txt" 2>&1
    chk "WHOAMI returns session info" "$TMP/$mode-info.txt" "OK WHOAMI nick=checker"
    chk "STATS returns statistics" "$TMP/$mode-info.txt" "STATS clients="
    chk "HELP returns help" "$TMP/$mode-info.txt" "SAY <text>"

    # 7. 文件下载：sendfile 零拷贝 [F15]
    rm -f downloads/test.bin
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN filer" -c "DL test.bin" -l 3 >"$TMP/$mode-dl.txt" 2>&1
    chk "FILE header received" "$TMP/$mode-dl.txt" "FILE test.bin"
    if cmp -s shared/test.bin downloads/test.bin; then
        ok "sendfile transfer matches source file"
    else
        bad "sendfile transfer does not match source file"
    fi

    # 8. 文件下载：read/write 普通拷贝（对比用）
    rm -f downloads/test.bin
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN filer2" -c "DLC test.bin" -l 3 >"$TMP/$mode-dlc.txt" 2>&1
    if cmp -s shared/test.bin downloads/test.bin; then
        ok "read/write copy matches source file"
    else
        bad "read/write copy does not match source file"
    fi

    # 9. 非法输入不应导致崩溃
    "$BIN/chatbatch" -h 127.0.0.1 -p "$port" \
        -c "LOGIN bad" -c "DL ../../etc/passwd" -c "SAY " -c "NOSUCHCMD" -l 1 \
        >"$TMP/$mode-bad.txt" 2>&1
    chk "rejects illegal file name" "$TMP/$mode-bad.txt" "ERR invalid file name"
    chk "unknown command returns an error" "$TMP/$mode-bad.txt" "ERR unknown command"
    if kill -0 "$SRV_PID" 2>/dev/null; then
        ok "server still alive after malformed input"
    else
        bad "server crashed after malformed input"
    fi

    stop_server

    # 10. 服务端日志里应有的特性痕迹
    chk "server log mentions epoll" "$TMP/srv-$mode.log" "epoll"
    if [ "$mode" = "thread" ] || [ "$mode" = "prefork" ] || [ "$mode" = "procpool" ]; then
        chk "server log mentions thread pool" "$TMP/srv-$mode.log" "thread pool"
    fi
    if [ "$mode" = "prefork" ]; then
        chk "server log mentions prefork" "$TMP/srv-$mode.log" "prefork"
    fi
    if [ "$mode" = "procpool" ]; then
        chk "server log mentions worker dispatch" "$TMP/srv-$mode.log" "worker"
    fi
    if [ "$mode" = "sync" ]; then
        chk "server log mentions sync network" "$TMP/srv-$mode.log" "sync network"
    fi
}

# =====================================================================
echo "======================================================"
echo " unix-chatd automated test start"
echo "======================================================"

for f in "$BIN/chatserver" "$BIN/chatbatch" "$BIN/chatclient" "$BIN/loadtest"; do
    if [ ! -x "$f" ]; then
        echo "missing binary $f , please run make first"
        exit 1
    fi
done

mkdir -p shared downloads
if [ ! -f shared/test.bin ]; then
    head -c 1048576 /dev/urandom >shared/test.bin
    echo "created test file shared/test.bin (1MB)"
fi

run_case thread 19001
run_case sync 19002
run_case prefork 19003
run_case procpool 19004

# ---------------------------------------------------------------------
# 并发压测
# ---------------------------------------------------------------------
echo "  ---- concurrency load test (epoll + thread pool + conn pool) ----"
if start_server thread 19005 --threads 4 --pool 64 --heartbeat 0; then
    "$BIN/loadtest" -h 127.0.0.1 -p 19005 -c 20 -m 5 -i 20 >"$TMP/load.txt" 2>&1
    cat "$TMP/load.txt"
    chk "load test: no errors" "$TMP/load.txt" "errors=0"
    chk "load test: all echoes received" "$TMP/load.txt" "echoes=100"
    if grep -q "round-trip latency" "$TMP/load.txt"; then
        ok "load test: latency stats printed"
    else
        bad "load test: missing latency stats"
    fi
    stop_server
fi

# ---------------------------------------------------------------------
echo "  ---- simulated delay --delay effect [F12] ----"
if start_server thread 19006 --threads 4 --pool 32 --delay 50 --heartbeat 0; then
    "$BIN/loadtest" -h 127.0.0.1 -p 19006 -c 4 -m 3 -i 0 >"$TMP/load-delay.txt" 2>&1
    if grep -q "avg=" "$TMP/load-delay.txt"; then
        avg=$(sed -n 's/.*avg=\([0-9.]*\)ms.*/\1/p' "$TMP/load-delay.txt")
        echo "    with --delay 50, measured average round-trip: ${avg} ms"
        if [ -n "$avg" ] && [ "${avg%.*}" -ge 45 ]; then
            ok "simulated delay works (measured >= 45ms)"
        else
            bad "simulated delay had no effect (measured ${avg} ms)"
        fi
    else
        bad "delay test produced no latency data"
    fi
    stop_server
fi

# ---------------------------------------------------------------------
echo "======================================================"
echo " result: PASS=$PASS  FAIL=$FAIL"
echo " log dir: $TMP"
echo "======================================================"
if [ "$FAIL" -gt 0 ]; then
    exit 1
fi
exit 0
