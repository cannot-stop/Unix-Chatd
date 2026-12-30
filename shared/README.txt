这个目录是服务端「DL / DLC」命令的文件来源目录。

用法：
  1. 把要演示的文件放到这里，例如：
       head -c 52428800 /dev/urandom > shared/big.bin
  2. 客户端里输入：  /dl big.bin     （服务器用 sendfile 零拷贝发送）
                     /dlc big.bin    （服务器用 read/write 普通拷贝，对比用）
  3. 文件会下载到客户端当前目录的 downloads/ 下。

安全限制（room.c: filename_ok）：
  - 文件名里不能带 / 或 \，不能包含 ..，不能以 . 开头，
  - 因此不存在目录穿越读取任意文件的问题。
