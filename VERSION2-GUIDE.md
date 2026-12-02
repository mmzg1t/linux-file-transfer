# 仓库第二版：代码修改详解

本轮把之前的文件名功能、学习路线中的日志/异常处理阶段、进度/超时阶段合并为 GitHub 仓库第二版。LFT2 是协议标记，不是提交编号。代码保持单线程，不在本轮加入线程池。

## 1. 先看完整执行流程

客户端：参数校验 -> 打开本地文件 -> 带超时连接 -> 发送元数据 -> 等待审核 -> 循环读取和发送、更新进度 -> 等待保存确认 -> 关闭资源。

服务器：打开日志 -> 切换接收目录 -> 启动监听 -> accept -> 记录对端地址 -> 接收和检查元数据 -> 检查目标名 -> 建立临时文件 -> 回复允许上传 -> 接收内容 -> 检查关闭文件结果 -> 无覆盖发布 -> 回复结果 -> 关闭连接 -> 下一次 accept。

每一项都对应日志中的 phase。服务器协议拒绝不属于整个服务的致命错误，清理当前请求后继续接收连接。

## 2. common.h：为收发传递必要上下文

~~~c
struct io_context {
    int fd;
    int timeout_ms;
    size_t transferred;
};
~~~

fd 是当前连接的 socket 描述符。timeout_ms 是该连接的无进展等待期限。transferred 表示最近一次 send_all/recv_exact 实际处理了多少字节，每次调用开始归零；即使调用失败，也能取得部分进度。

原来的 send_all(fd, buffer, n) 变为 send_all(&io, buffer, n)。不把设置保存在一个全局 timeout 变量里，而是随连接传递，之后改成多线程时更容易继续使用。

函数返回值仍是 0 成功、-1 失败；错误原因放在 errno 中。协议结果则使用 TRANSFER_* 状态码。两者不是同一层：errno 说明本机操作为什么失败，协议码用于双方通信。

新增 TRANSFER_TIMEOUT=6，向客户端解释服务端超时。但如果连接已经断开，回复也可能发送失败，必须以服务端日志辅助诊断。

## 3. common.c：统一日志

log_message(level, role, format, ...) 接收 printf 风格的参数。示例：

~~~c
log_message("INFO", "server",
            "peer=%s phase=receive file=\"%s\" expected=%u",
            peer, name, (unsigned)total);
~~~

输出类似：

~~~text
[2026-10-29 18:30:00+0800] INFO  server peer=192.168.33.138:45000 phase=receive file="demo.txt" expected=10000
~~~

字段作用：

- 时间包含时区，用于对照两个虚拟机的事件；两边时钟可能有差异。
- INFO 记录连接、开始接收、进度、保存和回复；WARN 记录拒绝请求或清理/回复失败；ERROR 记录网络或文件操作失败。
- role 区分 client/server。
- peer 记录对端 IP 与端口；两个连接可以来自同一 IP 的不同临时端口。
- phase 标识失败位置，不用靠猜测判断是接收、关闭文件还是发布失败。
- received/written/expected 辅助分析传输了多少、还缺多少。

默认写 stderr；指定 --log 后，终端与文件各输出一份。va_list 不能在第一次格式化后直接复用于第二次输出，因此每次 vfprintf 前用 va_copy 建立副本，并用 va_end 结束。

log_message 进入时保存 errno，退出前恢复。否则日志中调用时间函数、文件输出等操作，可能改变调用者正在处理的错误码。关键失败处仍会先把 errno 保存到局部变量，确保错误与操作对应。

日志路径在服务器 chdir 之前打开。--log ./logs/server.log 相对于启动目录解释，之后向已打开的文件流输出，不随 chdir 改变位置。父目录需要自行创建。文件采用追加模式，每条日志刷新；这不是 fsync，也不承诺断电不丢日志。

## 4. 为什么不用一个无限 recv 循环实现超时

原来的 recv_exact 会一直等待收到足够数据。客户端保持连接却不再发数据时，单线程服务器一直卡在这里。

现在 transfer() 统一完成 send_all/recv_exact 的字节循环：

1. 用 CLOCK_MONOTONIC 取得毫秒时间，算出 deadline。
2. 用 MSG_DONTWAIT 尝试发送或接收，防止系统调用无限阻塞。
3. n>0：累计实际字节，并重新计算 deadline。
4. n=0：接收端表示提前 EOF，按本协议视为消息不完整；发送端视为失败。
5. EINTR：重试，但不延长 deadline。
6. EAGAIN/EWOULDBLOCK：当前没有进展，进入 poll 等待。
7. poll 超时：设置 errno=ETIMEDOUT，返回失败。

~~~text
deadline = 当前单调时间 + 超时时间
    |
尝试 send/recv
    |-- 有字节进展 --> 累计数量，重置 deadline
    |-- 暂时不可用 --> poll 等待到 deadline
    |-- 信号中断   --> 保留 deadline，重试
    |-- EOF/错误   --> 返回失败
~~~

只延长真实字节进展对应的期限，避免信号中断或重复就绪通知使调用永远不超时。poll 发生 HUP 时也不能直接丢弃连接，因为缓冲区可能还有未读数据；代码让 recv 继续判断。

每次 send_all/recv_exact 开始单独计时。在同一次调用内持续有数据就可以超过 --timeout 的总时长。多个头部字段分开调用，因此也没有整体元数据时间预算。这是无进展超时，不是慢速攻击防护或总传输时限。

SO_RCVTIMEO/SO_SNDTIMEO 也是可选方案，但只设置它们不能控制 poll 等待。本轮显式用 poll 和时间期限，把连接及收发的等待方式统一，避免把 EAGAIN 简单无限重试。

## 5. 为什么用 CLOCK_MONOTONIC

日志需要现实时间，便于人阅读；计算耗时和期限需要单调时钟。手动改系统日期可能让现实时间前后跳变，不能依赖它判断过去了几秒。

monotonic_ms() 不用于显示日期，只用于 deadline、传输耗时和进度刷新间隔。默认 CLOCK_MONOTONIC 不把系统挂起时间计算在内，本轮不针对休眠中的虚拟机实现真实世界绝对期限。

## 6. connect_with_timeout：连接也需要期限

阻塞 connect 可能等待较长时间。实现顺序是：

1. fcntl 读取原有状态，临时加上 O_NONBLOCK。
2. connect 立即成功则直接完成；返回 EINPROGRESS 等待连接结果。
3. poll 等待 POLLOUT，并使用同一个连接期限。
4. socket 可写不等于连接成功，必须 getsockopt(SO_ERROR) 检查。
5. 恢复原有文件状态标志，返回结果。

后续 send/recv 使用单次调用的 MSG_DONTWAIT，因此不会依赖整个 socket 一直保持 O_NONBLOCK。监听 accept 仍是阻塞的，没有客户端时服务器继续等待，不套用上传超时。

## 7. 客户端：正确的进度含义

report_progress() 在开始、结束和失败时强制输出，中间最多约每 500 毫秒输出一次，避免每 4096 字节刷一条日志。

~~~text
进度 = 已提交发送的文件字节 / 文件总字节 * 100%
平均速率 = 已发送字节 / 从内容发送阶段开始经过的时间
~~~

只统计文件内容，不包含头部和协议回复；速率使用 MiB/s，不是网络链路测速。耗时以毫秒计，极快的文件可能显示 0.00s 或 0.00MiB/s。

send_all 可能只发了一部分就失败，因此先读取 io.transferred 更新 sent，再报告失败；不会错误地把整块 n 字节都当成发送完成。

100% 之后日志进入 phase=confirmation，并等待第二个状态码。只有服务器回复成功才输出 phase=complete state=server-confirmed。若最终确认超时，程序返回非零退出码，即使之前已经显示 100%。

空文件也会走审核和确认阶段，进度按 100% 表示不需要发送内容，仍然不省略保存确认。

读取文件时区分 ferror 和提前 EOF，后者常见于上传期间源文件变短。上传期间仍不应修改文件，当前没有源文件快照或端到端校验协议。

## 8. 服务端：错误上下文和清理

accept() 取得 remote，inet_ntop 转换 IP，ntohs 转换客户端端口，组合成 peer 字符串并传给 receive_file。它只用于日志，不影响实际连接路由。

receive_file 的 phase 随处理推进，单一 cleanup 负责释放资源。temporary_created 表示临时文件是否真的创建过，output 为 NULL 表示文件流已关闭或没有打开：

- 不合法的原始名字不直接写入日志，避免控制字符破坏日志；合法后才复制到以 NUL 结尾的 name。
- 收发失败先记录 errno 与阶段，ETIMEDOUT 对应协议码 6。
- io.transferred 让 received 包含最后一次失败调用读到的部分数据。
- written 是 fwrite 已接受的字节数，不代表已同步到磁盘；收到一部分缓冲区后就失败时，received 可以大于 written。
- fclose 也要检查。缓冲写入失败可能到 fclose 时才暴露，失败时不能创建最终名字。
- link 失败且 errno=EEXIST 时报告冲突；其他发布错误按文件 I/O 错误记录。
- cleanup 对仍打开的流调用 fclose，对已创建的临时名字调用 unlink，失败本身也记录 WARN。
- 已发布成功但临时名字清理失败时，最终文件仍然保存成功，同时记录清理警告。
- main 尝试发送最终状态，关闭当前连接，继续 accept。单个坏连接不退出整个服务器。

强制终止服务进程不属于正常错误路径，尚未实现信号驱动的优雅退出，可能留下临时文件。

## 9. 测试设计

test_io.c 用 socketpair 构造真实本地 socket，不依赖网络地址：

- 对端不发送：接收超时。
- 对端不读且发送缓冲区很小：发送超时，并检查部分进度。
- 每 10ms 触发信号：确认 EINTR 不能无限延长期限。
- 每 150ms 发送一个字节，累计超过单次 400ms 超时值：证明真实进展会重置期限。
- 对端正常关闭：收齐预期内容之后，再读取可识别 EOF。

test_transfer.py 保留文件名与防覆盖检查，并新增：

- 正常客户端输出进度与最终保存确认。
- 不完整头部不再使服务器永久等待。
- 发部分内容后保持连接不动，服务器返回超时、日志字节数正确、清理临时文件，下一次上传仍成功。
- 模拟服务器不发审核、收完内容不发最终确认、连接重置，验证客户端失败退出。
- 连接拒绝、日志文件落盘、超时参数校验。
- 通过 RLIMIT_FSIZE 和忽略 SIGXFSZ，使文件写入确定失败，验证缓冲写入/关闭检查及未完成文件清理。无需真的写满磁盘，不依赖测试用户是否为 root。

CMake 注册 CTest。GitHub Actions 在你提交并推送后执行 Ubuntu 编译和测试。本机未提供可用的 Linux 环境，因此不要把“测试代码已写好”理解为“全部运行通过”。

## 10. 如何实践调试

先用 Debug 构建。服务器终端：

~~~bash
gdb --args ./build/file_server --port 9000 --dir ./uploads --timeout 120
~~~

GDB 内：

~~~text
break receive_file
run
~~~

另一个虚拟机启动客户端，调试时也使用 --timeout 120。断点命中后用 info args 查看连接参数，用 next 单步、bt 查看调用栈、continue 继续。断点暂停太久会触发另一端的正常超时，所以需要临时放宽期限。

定位失败优先看日志：peer -> phase -> error/status -> received/written。只有确有必要时再下断点；无须为演示调试主动制造代码崩溃。

## 11. Git 提交流程

Windows 当前工程保留全部改动，尚未替你提交或推送。先 git diff 阅读，再同步到虚拟机构建并运行测试。测试通过后：

~~~text
git add .
git diff --cached
git commit -m "v2: 文件名与防覆盖、日志、上传进度和超时"
git push
~~~

Actions 工作流为新增文件，会在此次推送后运行；到仓库的 Actions 页面查看构建与测试结果。

## 参考

- [poll(2)](https://man7.org/linux/man-pages/man2/poll.2.html)
- [socket(7)](https://man7.org/linux/man-pages/man7/socket.7.html)
- [clock_gettime(2)](https://man7.org/linux/man-pages/man2/clock_gettime.2.html)
