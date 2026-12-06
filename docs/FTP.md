# LanDrop 内嵌 FTP 服务器

LanDrop 现在自带一个 FTP 服务器。它随应用启动而自动启动，不需要在界面里打开任何开关；Windows 资源管理器、`curl`、Python `ftplib`、FileZilla、lftp 等标准 FTP 客户端可以直接连接，不需要对端也安装 LanDrop。

## 默认行为

| 项目 | 默认值 | 说明 |
|------|--------|------|
| 监听端口 | `2121` | 非特权端口，Linux 下无需 root；被占用时自动尝试 `2122`、`2123`……最多 100 个候选（`2121`–`2220`），并在界面顶部显示实际端口 |
| 根目录 | 接收目录 | 与“接收目录”保持一致；修改接收目录后 FTP 根目录随之变化 |
| 认证 | 匿名读写（受接收开关约束） | 任意用户名/密码均可登录；匿名写入（上传/删除/重命名/建目录）跟随“允许其他设备发送文件”开关，关闭时匿名只读。可在 `settings.ini` 中配置固定用户名和密码，认证用户不受该开关限制。凭据必须是 UTF-8 且不超过 256 字节；配置无效时 FTP 服务器拒绝启动，不会退化为匿名或空密码模式 |
| 编码 | UTF-8 | 支持 `OPTS UTF8 ON`；Windows 客户端未协商 UTF-8 时按系统 ANSI 代码页转换路径 |
| 地址族 | IPv4 | 与 LanDrop 主协议一致；PASV/EPSV/PORT/EPRT 均支持 |
| 并发会话 | 最多 16 个 | 每个会话独立线程；超过上限返回 `421` |

FTP 服务器只监听 TCP，不发送 UDP 广播；它与 LanDrop 的 TCP `47653` / UDP `47654` 互不影响。界面上的“允许其他设备发送文件”开关不会关闭 FTP 监听或下载，但会约束匿名写入：关闭该开关时，匿名客户端只能读取，`STOR`/`APPE`/`DELE`/`MKD`/`RMD`/`RNFR`/`RNTO` 会返回 `550`。配置了 `ftp_user`/`ftp_password` 后，认证用户的写入不受该开关限制。FTP 仍随应用启动，按本节的 `ftp_port`/`ftp_root` 配置运行。

端口回退规则：配置端口被占用时按 `+1`、`+2`……依次尝试，默认范围是 `2121`–`2220`。如果配置的是 `1024` 以下的端口但无法绑定（没有权限或端口被占用），服务器不会去占用相邻的 `22`（SSH）、`23`（Telnet）等特权端口，而是直接回退到 `2121`–`2220`，并在运行日志中记录原因。Linux 普通用户如果需要真正使用 `21` 端口，可执行 `sudo setcap cap_net_bind_service=+ep /path/to/landrop` 后重启应用；没有该权限时请使用 `2121` 或更高端口。

## 快速连接

Windows 资源管理器地址栏：

```text
ftp://192.168.1.100:2121/
```

默认匿名登录；如果配置了用户名和密码，资源管理器会弹出登录框。也可以使用：

```bash
# 上传
curl -T local-file.bin ftp://192.168.1.100:2121/local-file.bin

# 下载
curl -O ftp://192.168.1.100:2121/local-file.bin

# 列出目录（EPSV 或 PASV）
curl ftp://192.168.1.100:2121/

# 强制使用传统 PASV
curl --disable-epsv ftp://192.168.1.100:2121/
```

Python 示例：

```python
import ftplib
ftp = ftplib.FTP()
ftp.connect("192.168.1.100", 2121)
ftp.login("anonymous", "user@example.com")
with open("local-file.bin", "rb") as source:
    ftp.storbinary("STOR /local-file.bin", source)
with open("downloaded.bin", "wb") as target:
    ftp.retrbinary("RETR /local-file.bin", target.write)
ftp.quit()
```

### 命令行 `ftp` 客户端的远程文件名

`ftp` 的 `send`/`put` 在不写第二个参数时，会把**本地路径原样**当作远程文件名，而不是只取文件名。例如：

```text
ftp> send /home/wen/Downloads/LanDrop/test/report.zip
local: /home/wen/Downloads/LanDrop/test/report.zip remote: /home/wen/Downloads/LanDrop/test/report.zip
150 Opening BINARY mode data connection.
226 Transfer complete.
```

客户端发送的是 `STOR /home/wen/Downloads/LanDrop/test/report.zip`。如果该路径的父目录在 FTP 根目录下不存在，LanDrop 会取文件名 `report.zip` 存放到**当前 FTP 目录**（登录后默认就是 FTP 根目录，例如 `C:\Users\wen\Downloads\LanDrop`），并在运行日志中记录这次回退；不会在 FTP 根目录下创建 `home/wen/...` 目录树。因此上面的命令可以直接使用。

规则说明：

- 只有目标父目录不存在时才回退；如果 `/home/wen/Downloads/LanDrop/test` 在 FTP 根目录下确实存在，文件仍会按原路径上传。
- 路径以 `/` 结尾（明确表示目录）时不会回退，`STOR /path/` 返回 `550`。
- 回退后的文件名仍要经过完整路径安全校验，不能借此访问 `.landrop-parts` 缓存目录或逃逸出 FTP 根目录。
- 相对路径（如 `send test/report.zip`）的父目录不存在时同样回退到当前目录。
- 回退只保留文件名；来自不同目录的两个同名文件会相互覆盖，需要保留目录时请显式指定远程路径。
- 如果希望明确指定远程名，仍推荐使用两参数形式：

```text
ftp> send /home/wen/Downloads/LanDrop/test/report.zip report.zip
ftp> lcd /home/wen/Downloads/LanDrop/test
ftp> put report.zip
```

`curl -T 本地文件 ftp://host:2121/` 会自动使用本地文件的基本名，行为不变。

## 配置

FTP 没有界面开关。高级配置位于 `settings.ini`，默认与可执行文件放在同一目录（便携布局）：

- Windows：`LanDrop.exe` 同目录的 `settings.ini`
- Linux：`landrop` 同目录的 `settings.ini`

配置文件的选择规则：

1. 可执行文件目录中已经存在 `settings.ini` 时，直接读取并使用该文件，不会用默认配置覆盖它；即使该目录后来变成只读，也优先使用已有的配置文件。
2. 可执行文件目录可写但还没有 `settings.ini` 时，首次启动生成默认配置（包含 `ftp_port=2121`）。
3. 可执行文件目录不可写且没有 `settings.ini` 时，回退到用户配置目录：
   - Windows：`%APPDATA%\LanDrop\settings.ini`
   - Linux：`$XDG_CONFIG_HOME/landrop/settings.ini`，通常为 `~/.config/landrop/settings.ini`

旧版本的用户配置目录中的 `settings.ini` 会在首次启动时自动迁移到可执行文件目录（如果可写）；迁移时保留接收目录等配置，但“允许其他设备发送文件”不继承旧文件中的关闭状态，新的便携配置首次生成时默认开启接收。运行日志默认也写在可执行文件目录的 `landrop.log`，超过约 4 MiB 时轮转为 `landrop.log.1`；可用界面中的“日志”按钮（Linux 也可按 `Ctrl+L`）查看，或用 `tail -f landrop.log`。如果配置文件所在目录只读，读取仍可正常进行，但修改设置或写日志会失败并在界面/日志中提示。

```ini
# FTP 根目录（必须是绝对路径）。留空或删除此行表示跟随“接收目录”。
ftp_root=D:\LanDrop-FTP

# 监听端口。0 不允许；默认 2121。
# 被占用时自动尝试 2122、2123……最多到 2220。
# 1024 以下为特权端口：Linux 普通用户无法绑定时会自动回退到 2121 并记录日志。
ftp_port=2121

# 用户名和密码。两行都为空时启用匿名读写。
# 设置用户名后，密码也必须匹配（允许空密码）。
ftp_user=landrop
ftp_password=change-me
```

保存后重启 LanDrop 生效。配置值两端的空白会被去掉；密码以明文保存在本地配置文件中，不要把该文件同步到不受信任的位置。Linux 上新写入的 `settings.ini` 权限为 `0600`；Windows 上会把文件 DACL 收紧为仅当前用户（NTFS 等支持 ACL 的文件系统；FAT/部分网络共享无法设置 ACL，此时文件的可读范围由该文件系统决定）。旧的宽松权限文件会在下一次保存时收紧。`ftp_user`/`ftp_password` 必须为 UTF-8 且不超过 256 字节，且设置密码时必须同时设置用户名；任一凭据行不合法时，FTP 服务器不会启动并在运行日志中说明原因，避免只加载半个凭据而意外变成匿名或空密码登录。如果配置文件存在但无法读取，或超过 64 KiB 而无法安全解析，也同样不会以匿名模式启动 FTP；请修正文件权限或内容后重启。FTP 与 LanDrop 点对点传输同时写同一个目标路径时，按文件系统语义后写入者覆盖先写入者，请避免并发写同一文件。

## 协议支持

已实现 RFC 959 的核心命令以及 Windows Explorer / FileZilla / curl 常用的扩展：

- 登录：`USER`、`PASS`、`QUIT`、`NOOP`、`SYST`、`FEAT`、`OPTS UTF8 ON`、`CLNT`
- 目录：`PWD`、`CWD`、`CDUP`、`MKD`、`RMD`、`LIST`、`NLST`、`MLSD`、`MLST`、`STAT`
- 传输：`TYPE I/A`、`MODE S`、`STRU F`、`PASV`、`EPSV`/`EPSV ALL`、`PORT`、`EPRT`、`RETR`、`STOR`、`APPE`、`REST`、`ABOR`
- 文件：`SIZE`、`MDTM`、`DELE`、`RNFR`、`RNTO`
- 兼容命令：`ALLO`、`ACCT`、`HELP`

说明：

- `TYPE A` 会被接受，但传输始终按二进制保存，避免文本模式换行转换破坏文件内容；现代客户端默认使用 `TYPE I`。
- `LIST` 输出标准 Unix 风格的长列表，Windows 资源管理器可解析；`MLSD` 提供机器可读的 `type/size/modify` 事实。目录和文件名以 UTF-8 发送；资源管理器/FEAT 协商 UTF-8 的客户端可以直接显示中文，老旧客户端若强制 ANSI 显示可能出现乱码。
- `REST` 支持下载和上传断点续传；`REST` 超出文件大小时返回 `554`。
- 主动模式（`PORT`/`EPRT`）会把数据连接地址限制为控制连接的对端 IP，避免 FTP bounce 被用作端口扫描跳板。
- 不支持 FTPS/TLS（`AUTH TLS` 返回 `502`），也不支持 IPv6。
- FTP 路径遵循目标文件系统的大小写规则：Linux/ext4 上 `Report.txt` 和 `report.txt` 是两个文件；Windows 上它们是同一个文件，上传第二个会覆盖第一个。需要保留两个大小写变体时，请在 Linux 侧先改名或分目录存放。

## 可靠传输

- **上传落盘后确认**：`STOR`/`APPE` 在收到数据连接 EOF 后先执行 `fsync`（Windows 为 `FlushFileBuffers`），成功后才返回 `226`。如果磁盘写入或刷新失败，返回 `426`，不会把未落盘的数据当作成功。
- **失败保留部分文件**：上传中断时保留已经写入的目标文件，客户端可以用 `SIZE` + `REST` 继续；这和标准 FTP 语义一致。
- **下载完整性**：按打开文件时记录的大小发送；源文件在传输中缩短会返回 `426`，不会把截断的文件当作成功。
- **64 位大小与偏移**：`SIZE`、`REST`、文件读写都使用 64 位偏移；32 位构建同样支持大于 4 GiB 的文件（Linux 编译带 `_FILE_OFFSET_BITS=64`，Windows 使用 `SetFilePointerEx`）。
- **超时与中止**：控制连接空闲 5 分钟关闭；数据连接 30 秒无进展中止；传输期间（包括数据通道阻塞、等待可写时）持续轮询控制连接，`ABOR` 会尽快停止数据流。Linux `sendfile()` 下载在客户端异常断开时不会把 SIGPIPE 传播成整个进程退出；应用退出会关闭监听并等待会话结束。
- **路径安全**：
  - 拒绝 `..` 逃逸、反斜杠、控制字符、Windows 设备名/ADS 名称、盘符和尾随空格/点；
  - 用规范化路径检查目标是否仍在 FTP 根目录内，拒绝指向根目录外的符号链接；
    - Windows 下额外拒绝路径中的重解析点（junction/symlink），防止目录联接逃逸；
  - 隐藏并禁止访问 LanDrop 的 `.landrop-parts` 续传缓存目录，包括大小写变体和带尾随点/空格的别名（即使当前 Linux 挂载本身区分大小写），防止大小写不敏感的 FUSE/SMB 挂载绕过；
  - 只暴露 UTF-8 文件名；Linux 上名称不是有效 UTF-8 字节序列的文件不会出现在列表中，也无法通过 FTP 访问。
- **登录保护**：配置凭据后，连续 5 次密码错误会返回 `421` 并断开，失败尝试之间有 500 ms 延迟。
- **匿名写入保护**：匿名模式下，上传、删除、重命名和建目录跟随“允许其他设备发送文件”开关；关闭接收后匿名客户端自动变为只读。应用启动时会在日志中明确提示当前是匿名读写还是匿名只读。
- **有界资源**：单条命令最长 8 KiB；目录列表最多 200,000 个条目且输出最大 16 MiB，超限直接返回 `550`；最多 16 个并发会话。

## 性能

- 数据连接使用 4 MiB socket 缓冲区（Windows 同时设置接收/发送缓冲；Linux 保留内核接收窗口自动调优）。
- 用户态转发使用 1 MiB 读写块，避免小包系统调用。
- Linux 下载优先使用 `sendfile()` 零拷贝；文件系统不支持时自动回退到带缓冲的 `read()+send()`。
- 控制连接设置 `TCP_NODELAY`，命令/响应延迟低；数据连接使用大块写入，Nagle 不构成瓶颈。
- PASV/EPSV 使用内核分配的临时端口，不需要预留端口段；Windows 防火墙按程序放行时，数据端口也随程序规则放行。

本机回环实测（Ubuntu 22.04，ext4，`curl` 64 MiB / 256 MiB）：

```text
64 MiB  上传：约 0.17 s（约 384 MiB/s）
64 MiB  下载：约 0.03 s（约 2.0 GiB/s）
256 MiB 上传：约 0.93 s（约 288 MiB/s）
256 MiB 下载：约 0.12 s（约 2.2 GiB/s）
```

局域网实际速度受网卡、交换机、Wi-Fi 和磁盘限制；千兆网络通常首先达到约 110–118 MB/s 的线速。

## 防火墙与安全边界

FTP 明文传输，**没有加密**。默认匿名读写意味着同一局域网内的任何人都可以读取、上传、覆盖或删除 FTP 根目录下的文件；关闭“允许其他设备发送文件”后，匿名写入会被拒绝，但下载仍然开放。请仅在可信局域网使用，或者通过 `settings.ini` 配置用户名/密码，并尽量把 `ftp_root` 指向专门的共享目录。

需要放行的端口：

- 控制连接：TCP `2121`（或实际显示/配置的端口）；
- 被动数据连接：服务器使用临时端口。Windows 防火墙按程序放行时通常自动覆盖；严格的企业防火墙/Linux `ufw` 需要允许该程序或动态端口范围，或者改用主动模式（不推荐，很多客户端默认被动）。

如果不需要 FTP，当前版本没有界面开关；请用系统防火墙阻止控制端口和被动数据端口，或不要运行 LanDrop。把 `ftp_port` 指向已占用端口并不能可靠地关闭 FTP，因为服务器会自动顺延到下一个可用端口。

## 为什么没有直接引入第三方 FTP 服务器库

评估过的常见方案都不适合本项目：

- `libftpd` 等小型库主要面向 Unix，维护停滞，缺少 UTF-8、Windows 和 64 位支持；
- ProFTPD、Pure-FTPd、vsftpd 是独立守护进程，无法嵌入单文件桌面应用；
- FileZilla Server 是独立 GPL 程序，不能作为库链接；
- Mongoose 等单文件网络库要么许可证不适合，要么没有成熟的 FTP 服务器实现；
- `libcurl`、Poco 的 FTP 支持都是客户端，不是服务器。

因此本实现只依赖项目已有的 `Socket`、`FileReader`/`FileWriter` 和 `CoreState`，保持零新增第三方依赖、Win7 兼容和 32/64 位可构建。协议范围聚焦在桌面客户端真正会用的命令上，并用 `curl`、Python `ftplib` 和内置测试客户端做了互操作验证。

## 测试

`tests/test_ftp.cpp` 覆盖：

- 自动启动、端口分配、端口被占用时顺延、低权限端口自动回退、停止后端口关闭；
- 首次运行生成 `settings.ini`（`ftp_port=2121`）、“允许其他设备发送文件”默认开启；从旧用户配置迁移时不继承旧的关闭状态，之后以便携配置为准；凭据配置无效时 FTP 拒绝启动；Linux 上 `settings.ini` 写入后权限为 `0600`，Windows 上收紧为当前用户 DACL（支持 ACL 的文件系统）；
- 客户端中断下载不会因 SIGPIPE 终止进程；数据通道阻塞时 `ABOR` 仍能及时响应；`sendfile` 不可用时的缓冲 `read`/`send` 回退路径及其 `ABOR` 行为；
- 匿名登录、配置凭据后的错误/正确密码；
- 关闭“允许其他设备发送文件”后匿名写入被拒绝、下载仍可用，重新开启后写入恢复；
- 4 MiB 上传/下载逐字节比对；
- `REST` 下载与上传续传；
- UTF-8 文件名、`LIST`/`MLSD`/`SIZE`/`MDTM`；
- `MKD`/`CWD`/`CDUP`/`RNFR`/`RNTO`/`DELE`/`RMD`；
- 主动模式 `PORT`；
- 并发会话；
- 严格客户端在收到 `150` 后才建立被动数据连接（下载与上传两个方向）；
- 传输持续时间超过控制连接空闲超时时，连接不会被误判为空闲而断开；
- 命令行客户端把本地路径当作远程名时，父目录不存在则按文件名回退到当前目录（含相对路径、尾斜杠拒绝、缓存目录保护）；
- 路径穿越、符号链接逃逸、缓存目录保护（包含大小写变体和尾随点/空格别名，Windows 与 Linux 均覆盖）；
- 目录列表条目上限、无数据连接时先拒绝列表、`EPSV ALL`；
- 32 MiB 吞吐采样。

运行：

```bash
bash build_linux.sh test
```

Windows 下：

```bat
build_windows.bat test
```

Windows 11 已实机验证以下互操作：

- 资源管理器 `ftp://127.0.0.1:2121/`：目录浏览（含中文文件名）、从 FTP 目录复制到本地、把本地文件复制到 FTP 目录；
- `curl`：`EPSV`、强制 `PASV`、8 MiB 二进制上传/下载；
- Python `ftplib`：`LIST`/`MLSD`/`SIZE`/`STOR`/`RETR`；
- .NET `FtpWebRequest`（被动模式）与系统 `ftp.exe`（主动 `PORT` 模式）；
- 经局域网 IP 的 `PASV` 地址回包。

上述上传/下载内容均经过 SHA-256 比对，逐字节一致。
