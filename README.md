# GitHub 第二版：文件名、日志、进度与超时

本轮合并先前的文件名扩展和日志/超时功能，作为仓库的第二次功能提交。协议标记仍为 LFT2；第三版、第四版仅是之前的学习阶段名称，不是本次 Git 版本号。

## 功能

- 保留文件名，校验名称，拒绝同名覆盖；完整接收后通过临时文件加硬链接发布。
- 每个连接上传一个文件，服务器依次处理连接，支持双虚拟机。
- 统一日志包含时间（含时区）、级别、角色、处理阶段，以及客户端地址、文件名和传输字节数等上下文。
- 默认日志写到终端 stderr；--log 同时向指定文件追加一份，立即刷新。
- 客户端显示已发送字节、百分比、耗时和平均速率；约每 0.5 秒更新，并输出开始与结束进度。
- --timeout 设置连接等待和网络收发无进展超时，默认 10 秒，范围 1～3600 秒。客户端和服务器各自配置。
- 收发超时、提前断开、文件写入/关闭失败时记录错误，正常错误路径清理临时文件，服务器继续处理下一连接。

100% 表示文件内容已全部交给客户端本地 socket；只有 state=server-confirmed 才表示收到服务器的保存确认。

## 构建与测试

在 Linux 中安装 GCC、CMake、Python 3 后，在工程目录运行：

~~~bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
~~~

也可以分别执行：

~~~bash
./build/test_io
python3 test_transfer.py --bin-dir build
~~~

io_timeouts 检查接收超时、发送缓冲区堵塞、部分字节统计、重复信号中断、持续进展重置超时及 EOF。file_transfer 检查文件名传输与防覆盖、非法输入、日志、进度、中断、头部和内容超时、客户端等待审核/最终确认超时、连接重置、连接拒绝，以及缓冲文件写入失败后的清理。

测试使用独立临时目录和空闲端口，不修改 uploads。Python 集成测试需要 Linux；若构建环境没有 Python 3，CTest 会只注册 C 的 I/O 检查，请确认测试列表中包含 file_transfer。

当前 Windows 执行环境未提供可用的 Linux 发行版或 C 工具链，本次没有执行 Linux C 编译及运行测试；已提供测试代码和 GitHub Actions 工作流，提交推送后可在 GitHub Actions 查看实际编译与测试结果。

## 双虚拟机运行

继续使用已经验证互通的 NAT 网络。以下服务器为 192.168.33.137，客户端为 192.168.33.138；地址变化时替换。两边都要同步代码并重新编译，服务器停止旧进程后启动新版本。

服务器：

~~~bash
cd ~/linux-file-transfer
mkdir -p uploads logs
./build/file_server --port 9000 --dir ./uploads --timeout 3 --log ./logs/server.log
~~~

客户端：

~~~bash
cd ~/linux-file-transfer
mkdir -p data logs
printf 'Repository version two\n' > data/demo-v2.txt
./build/file_client --host 192.168.33.137 --port 9000 --file ./data/demo-v2.txt --timeout 10 --log ./logs/client.log
~~~

服务器日志路径在 chdir 之前打开，相对于启动程序时的工程目录，因此本例写入工程的 logs/server.log，而不是 uploads/logs/server.log。日志父目录需要先创建。

服务器另开终端：

~~~bash
cd ~/linux-file-transfer
sha256sum uploads/demo-v2.txt
tail -f logs/server.log
~~~

客户端执行 sha256sum data/demo-v2.txt，对比哈希。再次上传同名文件应被拒绝。使用首次测试时尚未存在的文件名。

较大文件可这样创建：

~~~bash
dd if=/dev/zero of=data/progress-v2.bin bs=1M count=32
./build/file_client --host 192.168.33.137 --port 9000 --file ./data/progress-v2.bin --timeout 10
~~~

局域网很快时可能只看到开始和结束两条进度，这是正常的，并不人为减慢传输。

## 协议

~~~text
客户端 -> 服务端：[LFT2，4字节][名字长度，2字节][内容长度，4字节][名字]
服务端 -> 客户端：[审核状态，1字节]
客户端 -> 服务端：审核通过才发送文件内容
服务端 -> 客户端：[保存结果，1字节]
~~~

名字长度使用网络字节序的 uint16_t，内容长度使用 uint32_t。名字不含末尾 NUL。状态码如下：

| 码 | 含义 |
|---|---|
| 0 | 第一次允许上传；第二次保存成功 |
| 1 | 文件名不合法 |
| 2 | 目标名称已存在 |
| 3 | 文件超过 64 MiB |
| 4 | 文件 I/O 或连接传输失败 |
| 5 | 协议标记或字段不合法 |
| 6 | 服务端收发超时 |

超时或连接断开时，错误状态也可能无法发回；服务端日志保留错误原因。和最初只发长度与内容的协议不兼容，双方必须一起更新。

## 文件

| 文件 | 主要职责 |
|---|---|
| common.h / common.c | 状态码、参数校验、日志、计时、带超时收发与连接 |
| file_client.c | 文件读取、连接、审核、发送、进度、最终确认 |
| file_server.c | 监听、连接上下文日志、校验、接收、发布、失败清理 |
| test_io.c | 网络收发超时的底层行为检查 |
| test_transfer.py | 通过真实程序及模拟对端完成集成测试 |
| CMakeLists.txt | 构建程序并注册 CTest |
| .github/workflows/build.yml | 推送后在 Ubuntu 构建、测试 |
| VERSION2-GUIDE.md | 本轮设计与代码详细解释 |

## 限制

超时是网络操作内的“无字节进展”超时，不是整个上传的总时限；每次 send_all/recv_exact 开始计算，实际字节进展会重置期限。不同字段的调用分别计时。有效的慢速传输可以持续很久。没有连接时 accept 继续等待，不会因为 --timeout 自动停止服务器。文件系统 I/O 和日志 I/O 不在网络超时机制的控制范围内。

仍是单线程，当前客户端处理完成或超时后才处理下一个连接。未实现优雅退出；强制终止进程仍可能留下 .upload-* 临时文件。日志文件打开失败时程序退出；运行中日志介质故障时仍尝试输出终端，但没有日志轮转和持久性保证。

文件名长度为 1～255 字节，拒绝路径分隔符、NUL、ASCII 控制字符、单独的 . 和 ..，以及保留的 .upload- 前缀。接收目录应由服务器用户管理且支持硬链接。上传期间不要修改源文件。

保存确认不保证断电持久性。最终回复丢失时，文件也可能已经保存而客户端报告失败。不包含认证、加密、自动重试和断点续传。

参考：[poll(2)](https://man7.org/linux/man-pages/man2/poll.2.html)、[socket(7)](https://man7.org/linux/man-pages/man7/socket.7.html)、[clock_gettime(2)](https://man7.org/linux/man-pages/man2/clock_gettime.2.html)。
