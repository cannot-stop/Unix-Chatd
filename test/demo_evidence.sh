#!/usr/bin/env bash
# =====================================================================
# 演示素材采集脚本（录视频前跑一遍，拿到真实数据）
#   1. epoll + 线程池 + 连接池：50 并发压测数据
#   2. sendfile 零拷贝 与 read/write 普通拷贝 的速率对比
#   3. prefork 模式下 kill -9 一个 worker：自动补齐 + 连接回收
#   4. procpool 模式下 master 用 SCM_RIGHTS 派发 fd 的日志
# 用法: bash test/demo_evidence.sh
# =====================================================================
set -u
cd "$(dirname "$0")/.." || exit 1

cleanup() {
    pkill -x chatserver 2>/dev/null
    sleep 0.3
}

echo "==============================================================="
echo " 1. epoll + thread pool + conn pool: 50 clients x 20 messages"
echo "==============================================================="
cleanup
./bin/chatserver --mode=thread --port 19020 --threads 4 --pool 128 \
    --heartbeat 0 >/tmp/ev1.log 2>&1 </dev/null &
S=$!
sleep 1.3
./bin/loadtest -h 127.0.0.1 -p 19020 -c 50 -m 20 -i 20
echo "--- server stats log ---"
grep -a "stats\[\|thread_pool\|conn_pool:" /tmp/ev1.log | tail -3 | sed 's/^/  /'
kill "$S" 2>/dev/null
wait "$S" 2>/dev/null

echo
echo "==============================================================="
echo " 2. sendfile zero-copy vs read/write copy (50MB file)"
echo "==============================================================="
cleanup
[ -f shared/big.bin ] || head -c 52428800 /dev/urandom > shared/big.bin
ls -l shared/big.bin | sed 's/^/  /'
./bin/chatserver --mode=thread --port 19021 --heartbeat 0 -v >/tmp/ev2.log 2>&1 </dev/null &
S=$!
sleep 1.3
rm -f downloads/big.bin
./bin/chatbatch -h 127.0.0.1 -p 19021 -c "LOGIN f1" -c "DL big.bin" -l 4 2>&1 | tail -2 | sed 's/^/  /'
cmp -s shared/big.bin downloads/big.bin && echo "  verify: downloaded file is byte-identical to source" || echo "  verify: MISMATCH!"
rm -f downloads/big.bin
./bin/chatbatch -h 127.0.0.1 -p 19021 -c "LOGIN f2" -c "DLC big.bin" -l 4 2>&1 | tail -2 | sed 's/^/  /'
cmp -s shared/big.bin downloads/big.bin && echo "  verify: downloaded file is byte-identical to source" || echo "  verify: MISMATCH!"
echo "--- server log (time and throughput of both methods) ---"
grep -a "file transfer done" /tmp/ev2.log | sed 's/^/  /'
kill "$S" 2>/dev/null
wait "$S" 2>/dev/null

echo
echo "--- hard evidence for zero-copy: syscall counts via strace ---"
if command -v strace >/dev/null 2>&1; then
    count_syscalls() {   # $1=命令(DL 或 DLC)  $2=strace 输出文件
        cleanup
        # 用 timeout -s KILL 兜底：某些内核上 strace 收到 SIGTERM 后不退出，
        # 这里强制 14 秒后结束，保证脚本不会卡住
        timeout -s KILL 14 strace -f -e trace=sendfile,read,write -o "$2" \
            ./bin/chatserver --mode=thread --port 19021 --heartbeat 0 -q >/dev/null 2>&1 </dev/null &
        local p=$!
        sleep 2
        ./bin/chatbatch -h 127.0.0.1 -p 19021 -c "LOGIN sc" -c "$1 big.bin" -l 6 >/dev/null 2>&1
        wait "$p" 2>/dev/null
        cleanup
    }
    count_syscalls DL  /tmp/tr_sendfile.txt
    count_syscalls DLC /tmp/tr_copy.txt
    echo "  syscall counts for sendfile zero-copy (DL):"
    for sc in sendfile read write; do
        printf '    %-9s %s\n' "$sc" "$(grep -cE "[[:space:]]$sc\(" /tmp/tr_sendfile.txt)"
    done
    echo "  syscall counts for read/write copy (DLC):"
    for sc in sendfile read write; do
        printf '    %-9s %s\n' "$sc" "$(grep -cE "[[:space:]]$sc\(" /tmp/tr_copy.txt)"
    done
    echo "  note: zero-copy hands the data to the kernel; user space never touches it;"
    echo "        the copy path moves the same data with repeated read()/write() calls."
else
    echo "  (strace not installed, skipped. run: sudo apt install -y strace)"
fi

echo
echo "==============================================================="
echo " 3. prefork: kill -9 one worker, watch respawn and connection reaping"
echo "==============================================================="
cleanup
./bin/chatserver --mode=prefork --port 19022 --workers 4 --threads 2 \
    --heartbeat 0 >/tmp/ev3.log 2>&1 </dev/null &
S=$!
sleep 1.3
./bin/chatbatch -h 127.0.0.1 -p 19022 -c "LOGIN victim" -l 8 >/tmp/ev_victim.log 2>&1 &
sleep 1.0
W=$(ps --ppid "$S" -o pid= | head -1 | tr -d ' ')
echo "  master pid=$S, current workers:"
ps --ppid "$S" -o pid= | tr '\n' ' ' | sed 's/^/    /'
echo
echo "  sending kill -9 to worker $W"
kill -9 "$W" 2>/dev/null
sleep 3
echo "--- how the master reacts ---"
grep -a "killed by signal\|reaped\|re-spawned" /tmp/ev3.log | tail -5 | sed 's/^/  /'
echo "  workers now:"
ps --ppid "$S" -o pid= | tr '\n' ' ' | sed 's/^/    /'
echo
ps --ppid "$S" -o pid= | wc -l | sed 's/^/  worker count: /'
kill "$S" 2>/dev/null
wait "$S" 2>/dev/null

echo
echo "==============================================================="
echo " 4. procpool: master dispatches fds to workers via SCM_RIGHTS"
echo "==============================================================="
cleanup
./bin/chatserver --mode=procpool --port 19023 --workers 4 --threads 2 \
    --heartbeat 0 >/tmp/ev4.log 2>&1 </dev/null &
S=$!
sleep 1.3
for i in 1 2 3 4; do
    ./bin/chatbatch -h 127.0.0.1 -p 19023 -c "LOGIN w$i" -l 2 >/dev/null 2>&1 &
done
# 注意：这里不能用不带参数的 wait，否则会把后台的 chatserver 也等上（永不返回）
sleep 3
grep -a "SCM_RIGHTS\|received connection fd" /tmp/ev4.log | head -8 | sed 's/^/  /'
kill "$S" 2>/dev/null
wait "$S" 2>/dev/null

echo
echo "==============================================================="
echo " all evidence collected"
echo "==============================================================="
