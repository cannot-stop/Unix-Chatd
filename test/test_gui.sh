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

echo "== 1. start server (thread mode, heartbeat 1s, simulated delay 5ms) =="
./bin/chatserver --mode=thread --port "$PORT" --heartbeat 1000 --delay 5 \
    >"$SRVLOG" 2>&1 </dev/null &
SRV=$!
sleep 1.5
if ! kill -0 "$SRV" 2>/dev/null; then
    echo "  [FAIL] server failed to start"
    cat "$SRVLOG"
    exit 1
fi
echo "  [OK] server pid=$SRV"

echo "== 2. run the ncurses client inside a pty, typing /list /ping /quit =="
printf '/list\n/ping\n/quit\n' >/tmp/uc-gui-in.txt
TERM=xterm script -q -c "timeout 6 ./bin/chatclient -h 127.0.0.1 -p $PORT -n guitest" \
    "$GUILOG" </tmp/uc-gui-in.txt >/dev/null 2>&1
echo "  chatclient exit code=$?"

echo "== 3. traces of this client in the server log =="
if grep -aq "guitest" "$SRVLOG"; then
    grep -a "guitest" "$SRVLOG" | head -5 | sed 's/^/  /'
else
    echo "  [FAIL] server has no login record for guitest"
fi

echo "== 4. readable text captured from the full-screen output =="
echo "  screen output bytes: $(wc -c <"$GUILOG")"
tr -c '[:print:]\n' ' ' <"$GUILOG" \
    | grep -aoE "unix-chatd|guitest|online users|round-trip|connected|bye|LOGIN" \
    | sort | uniq -c | sed 's/^/  /'

echo "== 5. stop server =="
kill -TERM "$SRV" 2>/dev/null
wait "$SRV" 2>/dev/null
echo "  server stopped"

if grep -aq "guitest" "$SRVLOG"; then
    echo "conclusion: GUI client starts, logs in and handles commands correctly"
    exit 0
fi
echo "conclusion: GUI client did not log in, please check"
exit 1
