# 修改方案：按原文件名保存，拒绝覆盖

本文保留文件名扩展的学习记录。当前仓库第二版还包含日志、上传进度和超时，完整实现与执行步骤以 README.md 和 VERSION2-GUIDE.md 为准。公共收发函数现使用 io_context 指针；协议状态新增 6（超时）。以下原有文件名方案继续适用。

## 文件清单

更新 common.h、common.c、file_client.c、file_server.c，CMakeLists.txt 保持不变。test_transfer.py 为新增的 Linux 集成测试脚本。

两台虚拟机都同步这四份源文件并重新编译。旧客户端与新服务器、新客户端与旧服务器不能混用。当前 Windows 环境尚未完成 Linux 编译和运行验证。

## 1. common.h：约定双方接口

新增最大名称长度 255 字节、协议标记 LFT2、状态枚举。所有响应占一个字节，发送的是 uint8_t，不直接发送 enum 的内存。新增 valid_filename() 和 transfer_status_message() 声明。

## 2. common.c：校验名字并解释响应

valid_filename() 按明确长度扫描名称，拒绝空名称、超过 255 字节、路径分隔符、ASCII 控制字符（包括 NUL）、单独的 . 和 ..，以及临时文件前缀 .upload-。允许空格和 UTF-8 中文，但不检查编码有效性，长度按字节计算。

客户端也会调用此函数，但服务端仍然独立校验，不能依赖客户端。transfer_status_message() 把状态码转换成可读错误说明。原来的三个工具函数保留。

## 3. 客户端：提取名字，等待审核

```c
const char *name = strrchr(path, '/');
name = name ? name + 1 : path;
size_t name_length = strlen(name);
```

strrchr 找到最后一个 /；如果有，就取其后部分。./data/example.txt 变为 example.txt。目录不同但 basename 相同，服务器视为同名。

发送元数据时逐字段发送：4 字节 LFT2、2 字节名字长度、4 字节文件长度、名字。使用 htons/htonl 编码整数，不直接发送 C 结构体，避免填充和布局差异。

发送后调用 wait_for_server()。第一次状态为 0，才进入原有的文件发送循环；其他状态直接显示错误并退出。文件发完后第二次等待状态 0，才报告上传成功。

## 4. 服务端：审核、接收、发布

receive_file() 返回具体状态码，由 main() 发送最终状态；通过审核时，receive_file() 自己先发送一次 READY（0）。

执行顺序：

1. 收齐协议标记和长度字段，检查标记、文件名长度、文件内容大小。
2. 收齐名字，按明确长度检查，合法后追加本地字符串终止符。
3. lstat 检查同名目标。文件、目录、悬空符号链接均算冲突。
4. 创建临时文件；能创建并打开后才发送 READY。
5. 循环接收内容并写入临时文件；中断或错误时关闭并删除临时文件。
6. fclose 检查剩余缓冲写入是否成功。
7. link(temporary, name) 创建最终名字；成功后删除临时名字。
8. main() 发送最终状态，关闭当前连接并继续 accept。

### 为什么不能只检查一次再 rename？

检查之后，其他操作可能创建同名文件。普通 rename 可能替换这个刚出现的目标。link 的目标如果已经存在，会以 EEXIST 失败，不覆盖它。

```c
if (link(temporary, name) < 0) {
    if (errno == EEXIST) result = TRANSFER_EXISTS;
    else perror("publish file");
    goto cleanup;
}
```

link 不是复制文件内容，而是给完整的临时文件增加一个名字。随后 unlink(temporary) 只移除临时名字，最终名字仍保留内容。这里两个名字位于同一目录，要求文件系统支持硬链接；建议使用虚拟机内部 Linux 目录。

## 5. 两台虚拟机更新与运行

继续使用已经验证互通的 NAT 网络。以下假设服务器是 192.168.33.137，客户端是 192.168.33.138；若地址变化，请替换。

两台同步源码后，在各自的工程目录编译：

```bash
cd ~/linux-file-transfer
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
```

服务器先按 Ctrl+C 停止旧版本，再启动：

```bash
mkdir -p uploads
./build/file_server --port 9000 --dir ./uploads
```

启动信息应包含 protocol LFT2。

客户端：

```bash
mkdir -p data
printf 'File name protocol v2\n' > data/demo-v2.txt
./build/file_client --host 192.168.33.137 --port 9000 --file ./data/demo-v2.txt
sha256sum data/demo-v2.txt
```

服务器另一个终端：

```bash
cd ~/linux-file-transfer
sha256sum uploads/demo-v2.txt
```

哈希值应相同，接收目录中只出现 demo-v2.txt，不创建 data 子目录。

再次上传，客户端应报告：

```text
Upload rejected: File already exists
```

服务器旧文件不变。首次测试也应选用 uploads 中尚未存在的名字。第一版留下的 received.bin 不会被这个上传修改。

## 6. 验证

在任一 Linux 虚拟机的工程目录运行：

```bash
python3 test_transfer.py --bin-dir build
```

脚本在独立临时目录中启动测试服务器，无需停止自己的 9000 端口服务。当前还检查超时、日志、进度和写入失败等场景，详细内容见 VERSION2-GUIDE.md。

当前仍是单连接顺序处理，已加入可配置的网络无进展超时。强制杀死服务器可能留下临时文件；最终应答丢失时，客户端也可能在文件已经保存后报告失败。正常 success 不代表断电持久性。
