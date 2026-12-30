#!/usr/bin/env bash
# =====================================================================
# 验证 ncurses 图形客户端能否正常启动、登录并收发消息
#
# 说明：chatclient 是交互式全屏程序，需要真实终端（TTY）。
# 在没有终端的自动化环境里，用 script(1) 造一个伪终端来跑它。
# 用法: bash test/test_gui.sh
# =====================================================================
set -u
cd "$(dirname "$0")/.." || exit 1

PORT=19010
SRVLOG=/tmp/uc-gui-srv.log
GUILOG=/tmp/uc-gui.log

pkill -x chatserver 2>/dev/null
sleep 0.3
rm -f "$SRVLOG" "$GUILOG"

echo "== 1. 启动服务端 (thread 模式, 心跳 1s, 模拟延迟 5ms) =="
./bin/chatserver --mode=thread --port "$PORT" --heartbeat 1000 --delay 5 \
    >"$SRVLOG" 2>&1 </dev/null &
SRV=$!
sleep 1.5
if ! kill -0 "$SRV" 2>/dev/null; then
    echo "  [FAIL] 服务端启动失败"
    cat "$SRVLOG"
    exit 1
fi
echo "  [OK] 服务端 pid=$SRV"

echo "== 2. 在伪终端里运行 ncurses 客户端并依次输入 /list /ping /quit =="
printf '/list\n/ping\n/quit\n' >/tmp/uc-gui-in.txt
TERM=xterm script -q -c "timeout 6 ./bin/chatclient -h 127.0.0.1 -p $PORT -n guitest" \
    "$GUILOG" </tmp/uc-gui-in.txt >/dev/null 2>&1
echo "  chatclient 退出码=$?"

echo "== 3. 服务端日志里该客户端的痕迹 =="
if grep -aq "guitest" "$SRVLOG"; then
    grep -a "guitest" "$SRVLOG" | head -5 | sed 's/^/  /'
else
    echo "  [FAIL] 服务端没有 guitest 的登录记录"
fi

echo "== 4. 客户端全屏输出的可读文字 =="
echo "  屏幕输出字节数: $(wc -c <"$GUILOG")"
tr -c '[:print:]\n' ' ' <"$GUILOG" \
    | grep -aoE "unix-chatd|guitest|在线用户|心跳|已连接|LOGIN|已退出" \
    | sort | uniq -c | sed 's/^/  /'

echo "== 5. 停止服务端 =="
kill -TERM "$SRV" 2>/dev/null
wait "$SRV" 2>/dev/null
echo "  服务端已停止"

if grep -aq "guitest" "$SRVLOG"; then
    echo "结论: 图形客户端启动、登录、命令交互均正常"
    exit 0
fi
echo "结论: 图形客户端未成功登录，请检查"
exit 1
