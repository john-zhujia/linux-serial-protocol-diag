# Linux 设备通信故障复现、协议诊断工具与 C++17 `epoll`/IPC 守护网关（v1 + v2）

[![CI (C99 + C++17 + ASan/UBSan + ARM64 QEMU)](https://github.com/john-zhujia/linux-serial-protocol-diag/actions/workflows/ci.yml/badge.svg?branch=feat%2Fprotocol-diag)](https://github.com/john-zhujia/linux-serial-protocol-diag/actions/workflows/ci.yml)
![Language](https://img.shields.io/badge/Language-ISO_C99_%2B_C%2B%2B17-00599C)
![Platform](https://img.shields.io/badge/Platform-Linux_x86__64_%7C_ARM64_(QEMU)-2ea44f)
![Sanitizers](https://img.shields.io/badge/Sanitizers-ASan_%2B_UBSan_Clean-brightgreen)
![License](https://img.shields.io/badge/License-MIT-blue)

本项目基于上游开源仓库 [`cbrake/linux-serial-test`](https://github.com/cbrake/linux-serial-test)（固定基线 commit `6a28493`，MIT 许可证），在**保持上游默认串口测试模式 100% 兼容**的前提下，构建了 **「底层纯 C99 零开销协议核（v1）+ 上层现代 C++17 `epoll`/TCP/Unix IPC 守护网关（v2）」** 的双层嵌入式 Linux 架构。

### 系统架构与数据流总览（v1 纯 C99 协议核 + v2 C++17 异步网关）

```mermaid
flowchart LR
  subgraph HW["物理串口 / PTY 层"]
    UART["UART / USB-TTL (/dev/ttyACM0)<br/>或 socat PTY 故障注入对端<br/>termios O_NONBLOCK · VMIN=0 修复"]
  end

  subgraph C99["v1 纯 C99 零依赖协议核 (libserial_proto_core.a)"]
    PARSER["protocol.c + crc16.c<br/>7字段大端帧 · CRC-16/CCITT-FALSE<br/>5状态增量解析 · AA AA 55 重同步"]
    TXIO["proto_io.c<br/>短写续发缓冲<br/>EAGAIN / EINTR 恢复"]
    TXN["proto_txn.c<br/>CLOCK_MONOTONIC 截止时间<br/>单在途 FSM · seq_state[256]"]
  end

  subgraph CPP17["v2 现代 C++17 单线程 Reactor 守护服务 (serial-diagd)"]
    REACTOR["EpollReactor (UniqueFd RAII)<br/>epoll + timerfd + signalfd<br/>64-bit generation token 防 ABA<br/>idle_fd 防 EMFILE 死循环"]
    TCP["Observer 多路 TCP 广播<br/>Strategy 慢客户端背压隔离<br/>(DropOldest / DisconnectSlow)<br/>延迟擦除防迭代器 UAF"]
    IPC["100% 异步非阻塞 Unix IPC<br/>flock 单实例锁 + chmod 0600<br/>半包拼装 · 4KB 上限 · 空闲超时"]
  end

  CLI1["v1 诊断工具 (linux-serial-test)<br/>动态挂摘 POLLOUT (57,250→5次)<br/>--save-raw / --replay / JSON 报告"]
  CLI2["TCP 订阅客户端群<br/>(快端 800/800 零丢帧)"]
  CTL["控制端 (serial-diag-ctl)<br/>STATUS / QUERY / RESET / SHUTDOWN<br/>(半包 0.4ms 响应)"]

  UART <-->|"字节流收发"| PARSER
  UART <-->|"非阻塞 write"| TXIO
  PARSER --> TXN
  C99 <--> CLI1
  C99 <-->|"extern C 零开销复用"| REACTOR
  REACTOR --> TCP --> CLI2
  REACTOR <--> IPC <--> CTL
```

### 核心亮点一览（实测 8 + 8 = 16 阶段全绿）

| 版本 | 核心能力 | 关键实测指标 |
| --- | --- | --- |
| **v1 纯 C99 协议与非阻塞诊断核** | 7 字段大端二进制帧 + CRC-16/CCITT-FALSE、5 状态增量解析器（`AA AA 55` 重同步 + EOF 截断收口）、`proto_io` 短写待发缓冲、`CLOCK_MONOTONIC` 单在途事务 + `seq_state[256]`、离线 `--save-raw`/`--replay` 与 JSON 报告 | USB-TTL 真机（`/dev/ttyACM0`）跨 60 次单字节 `read()` 零误报拼齐 4 帧；动态挂摘 `POLLOUT` 使 `strace` 2 s 内 `poll()` 由 **57,250 次（99.83% 耗时）降至 5 次**；6 组 C 单测 + ASan/UBSan 0 告警 |
| **v2 C++17 `epoll` 守护网关与 ARM64 QEMU** | `UniqueFd` RAII、`EpollReactor`（`epoll` + `timerfd` + `signalfd` + **64 位 generation token 防 ABA 复用**）、Observer 多 TCP 广播（延迟擦除防 UAF）、Strategy 慢客户端隔离、全异步非阻塞 Unix IPC（`flock` 防多实例劫持 + `0600` + 半包/半关闭安全）、`EMFILE` idle-fd 止旋、TTY `VMIN=0` 修复、`systemd`/CI | 800 帧突发快端 **800/800 零丢帧**（慢端精准隔离）；16 路 TCP 并发 `320/320` 正常、卡死 IPC 挂起下另一路半包仅 **`0.4 ms`** 响应；1 s 空闲仅 **7 次 `epoll_wait`**、`SIGINT` **`7–15 ms`** ASan 0 泄漏退出；`104.5 KB` 畸形流 Fuzz 0 崩溃；3 s 稳态 `VmRSS 3.94 MiB` 0 漂移；**QEMU `aarch64` 真实跑通全部 7 组单测、`--replay` 及 `serial-diagd ↔ serial-diag-ctl` IPC** |

```bash
# 一键全量回归（v2 8 阶段含慢端隔离/Fuzz/ARM64 QEMU + v1 8 阶段）
python3 tests/run_v2_gateway_regression.py
python3 tests/run_regression.py
```

- **协议规范**：[docs/protocol.md](docs/protocol.md)
- **v1.0 首版与硬件回环证据**：[docs/v1-regression.md](docs/v1-regression.md)
- **核心原理、避坑点与 5 分钟面试讲解定稿**：[docs/interview-5min-guide.md](docs/interview-5min-guide.md)

---

## 1. 上游代码与个人新增划分

| 类别 | 文件 | 说明 |
| --- | --- | --- |
| **上游基线** | `linux-serial-test.c`（原始串口配置/收发/统计框架）、`LICENSES/`、`angstrom.cmake` | 保持默认不加 `--proto` 时原生行为完全兼容 |
| **个人新增：纯协议层（零 OS 依赖）** | `crc16.h/.c`、`protocol.h/.c`、`docs/protocol.md` | 7 字段大端二进制帧协议、CRC-16/CCITT-FALSE（`"123456789"` → `0x29B1`）、逐字段编解码（含负温度补码）、5 状态增量字节流解析器、`AA AA 55` 重同步、流结束截断收口 `proto_parser_finish()` |
| **个人新增：非阻塞 I/O 层** | `proto_io.h/.c` | 非阻塞发送待发缓冲区（`buf/len/offset`）、短写续发、`EAGAIN`/`EWOULDBLOCK`、`EINTR` 重试、可注入 `proto_write_fn` 写回调 |
| **个人新增：事务管理层** | `proto_txn.h/.c` | `CLOCK_MONOTONIC` 毫秒截止时间、单在途请求状态机（`IDLE`/`WAITING_RSP`）、256 字节 `seq_state` 历史表、正常/超时/迟到/重复/无关 5 分类与 RTT 统计 |
| **个人新增：诊断与离线重放层** | `proto_diag.h/.c` | 终端分类摘要、结构化 JSON 诊断报告（`--report`）、原始二进制捕获离线确定性重放（`--replay` / `--replay-chunk`） |
| **个人最小侵入集成** | `linux-serial-test.c`、`CMakeLists.txt` | 新增 `--proto` / `--proto-req` / `--rsp-timeout` / `--req-count` / `--save-raw` / `--replay` / `--report`；动态挂摘 `POLLOUT` 消除忙等；`CLOCK_MONOTONIC` 毫秒级 `-o`/`-i`；`POLLIN` 先于 `POLLHUP` 排空与 `sigaction`/`atexit` 资源清理；ASan+UBSan 构建选项 |
| **个人新增：自动化测试与回归** | `tests/test_*.c`（6 组 C 单测）、`tests/gen_fault_cases.c`、`tests/fixtures/01~05*.bin`、`tests/pty_fault_responder.py`、`tests/run_regression.py` | 严格 `-Wall -Wextra -Werror` + ASan/UBSan 单元测试、可脚本化 PTY 故障注入对端与一键 8 阶段自动回归 |

---

## 2. 构建与一键自动化回归

执行目录：`linux-serial-test/`

### 2.1 标准构建与 Sanitizer 构建

```bash
# 标准构建（自研 5 个 C 模块强制开启 -Wall -Wextra -Werror）
cmake -S . -B build && cmake --build build

# ASan + UBSan 调试构建
cmake -S . -B build-asan -DENABLE_SANITIZERS=ON && cmake --build build-asan
```

> 提示：在 GDB 下调试 `build-asan/linux-serial-test` 时，因 LeakSanitizer 与 `ptrace` 互斥，需加环境变量 `ASAN_OPTIONS=detect_leaks=0 gdb ./build-asan/linux-serial-test`。

### 2.2 一键运行全部 8 阶段回归（推荐）

```bash
python3 tests/run_regression.py
```

覆盖内容：
1. CMake 标准构建 + ASan/UBSan 双构建
2. 全部 6 组 C 单元测试（`-Wall -Wextra -Werror -fsanitize=address,undefined`：`test_crc16`、`test_protocol`、`test_parser`、`test_proto_io`、`test_proto_txn`、`test_proto_diag`）
3. 离线 `--replay` 回归（5 组故障 `.bin` × 分片大小 `1 / 3 / 64` 字节 = 15 组全校验）
4. 实时 PTY 故障注入（`01`～`05`）+ `--save-raw` 原始字节抓包与离线 `--replay` 逐字段一致性校验
5. 实时 PTY `--proto-req` 混合故障对端回归（正常应答 / 超时 / 迟到旧包不误完成新请求 / 重复应答 / 未知序号 / 垃圾前缀 / 坏 CRC / 坏版本 / 坏长度 / 3 字节慢分片）
6. 对端中途断开 `POLLHUP` 快速退出与 `SIGINT` 优雅退出 + ASan/LSan 零泄漏验证
7. `strace -c` 系统调用统计校验（确认等待应答与等待间隔期间零 `POLLOUT` 忙等）
8. `--proto` 毫秒级 `-o 1 -a 400` 移相稳定性 + 上游原生非 `--proto` 模式兼容性回归

---

## 3. 常用命令示例

### 3.1 离线重放固定故障样本并导出 JSON 诊断报告（无需串口/PTY）

```bash
./build/linux-serial-test \
  --replay tests/fixtures/03_garbage_badcrc_recover.bin \
  --replay-chunk 3 \
  --report /tmp/diag_03.json
```

### 3.2 PTY 实时请求-应答故障注入演练（2 个终端）

```bash
# 终端 1：创建 PTY 虚拟串口对（记下输出的两个 /dev/pts/X 与 /dev/pts/Y）
socat -d -d pty,raw,echo=0 pty,raw,echo=0

# 终端 2：启动脚本化故障对端（在 /dev/pts/Y 上注入超时/迟到/重复/坏包/分片）
python3 tests/pty_fault_responder.py --port /dev/pts/Y --scenario mixed_diag

# 终端 3：运行协议诊断客户端（在 /dev/pts/X 上发 6 个单在途请求，抓原始流并输出 JSON 报告）
./build/linux-serial-test -p /dev/pts/X -m -n \
  --proto-req --rsp-timeout 250 --req-count 6 -a 50 \
  --save-raw /tmp/capture.bin --report /tmp/mixed_diag.json
```

事后脱离 PTY 用同一份捕获文件 100% 复现解析统计：

```bash
./build/linux-serial-test --replay /tmp/capture.bin --replay-chunk 3
```

### 3.3 `strace` 核验无 `POLLOUT` 忙等

```bash
strace -c ./build/linux-serial-test -p /dev/pts/X -m -n \
  --proto-req --rsp-timeout 300 --req-count 2 -a 100
```

---

## 4. 新增命令行选项一览

| 选项 | 说明 |
| --- | --- |
| `--proto` | 启用自定义二进制帧协议模式（遥测发帧 + 增量解析） |
| `--proto-req` | 启用单在途 `QUERY`/`RESPONSE` 事务模式（隐含 `--proto`） |
| `--rsp-timeout <ms>` | 设置 `--proto-req` 应答超时时间（毫秒，默认 `500`，必须 `> 0`） |
| `--req-count <n>` | `--proto-req` 发送并结算 `N` 个请求后自动退出（默认 `0` 不限） |
| `--report <path>` | 将结构化 JSON 分类诊断报告写入指定路径 |
| `--save-raw <path>` | 将串口/PTY 接收到的原始字节落盘，用于离线确定性重放 |
| `--replay <path>` | 离线读取二进制捕获/样例文件运行协议解析与诊断报告（无需 `-p`） |
| `--replay-chunk <n>` | 离线重放每次喂入的块大小（默认 `64` 字节） |

---

## 5. 验证边界与实测证据声明

1. **离线单测与 PTY 回归（100% 自动化可复现）**：验证协议编解码、CRC-16、字节流重同步、非阻塞短写/`EAGAIN`/`EINTR`、`poll()` 无忙等、`CLOCK_MONOTONIC` 超时/迟到/重复应答隔离、`POLLHUP`/`SIGINT` 退出与 ASan/UBSan 零内存错误。PTY **不替代**真实 UART 的波特率偏差、时钟漂移与电气噪声测试。
2. **真实物理串口硬件回环（已实测）**：在 USB 转 TTL（`cdc_acm` `/dev/ttyACM0`，115200 bps，短接 `TXD ↔ RXD`）上完成 `--proto` 连续 4 帧（60 B）收发，观测到 15 B 帧被硬件自然拆成 15 次单字节 `read()`，增量状态机跨 60 次分片读取零错误拼包（详见 [docs/v1-regression.md](docs/v1-regression.md#L94-L114)）。
3. **STM32F103C8T6 双机联调（硬件选做项）**：本仓库已具备完整的二进制帧收发与故障诊断能力；接入 STM32 发帧联调时直接使用 `--proto` / `--proto-req` 指向 `/dev/ttyUSB0` 或 `/dev/ttyACM0` 即可，不阻塞后续项目推进。

---

## 6. 上游原生用法参考（`cbrake/linux-serial-test`）

不加 `--proto` / `--proto-req` / `--replay` 时，程序保持上游原生串口压力测试行为：

```bash
# 上游默认模式双端 PTY 回环示例
./build/linux-serial-test -p /dev/pts/RX -b 115200 -m -n -t -i 3
./build/linux-serial-test -p /dev/pts/TX -b 115200 -m -n -r -w 64 -a 400 -o 2
```

完整参数列表可通过 `./build/linux-serial-test --help` 查看。许可证遵循上游 MIT 协议（见 `LICENSES/`）。


---

## 7. v2 架构升级：C++17 `epoll` 守护网关、TCP 多客户端背压隔离、Unix IPC 与 ARM64 交叉编译

在完全保留 v1 纯 C99 协议核（`serial_proto_core`，`-std=c99 -Wall -Wextra -Wpedantic -Werror`）与上游 CLI 兼容的前提下，新增约 1,980 行现代 C++17 服务层（`cpp/`，`-std=c++17 -Wall -Wextra -Wpedantic -Werror`，且在 `-Wshadow -Wconversion -Wnull-dereference -Wformat=2 -Wnon-virtual-dtor -Woverloaded-virtual` 下 x86_64/ARM64 均 0 告警），直接补齐深圳嵌入式 Linux 应用岗高频考察的 **C++17 OOP/设计模式、`epoll` + `timerfd` + `signalfd`、TCP 并发、Unix Domain Socket IPC、`systemd` 守护化与 ARM64 交叉编译**：

| 新增模块 | 文件 | 核心能力 |
| --- | --- | --- |
| **RAII 资源管理** | `cpp/unique_fd.hpp` | `UniqueFd`（Rule of Five 禁拷贝仅移动、自复位保护）、`O_NONBLOCK|FD_CLOEXEC` 封装、`CLOCK_MONOTONIC` 微秒时钟、`/proc/self/status` `VmRSS` 监控 |
| **Linux `epoll` Reactor** | `cpp/epoll_reactor.hpp/.cpp` | 统一托管串口/PTY、TCP 监听与客户端、Unix Socket IPC、`timerfd` 定时心跳与 `signalfd`（`pthread_sigmask`）同步退出；引入 **64 位单调 generation token**（`ev.data.u64`）根治同批次 `close + accept` FD 复用导致的 ABA 误派发 |
| **多客户端网关 & 设计模式** | `cpp/diag_gateway.hpp/.cpp` | **Observer 模式**广播串口遥测（延迟擦除断连客户端杜绝 `unordered_map` 迭代器失效）；**Strategy 模式**（`DropOldest` / `DisconnectSlow`，无符号溢出安全）每连接独立有界缓冲隔离慢客户端；动态挂摘 `EPOLLOUT`；修复 Linux TTY `VMIN=0` `read()==0` 误判 EOF、`PROTO_TX_ERR` 写错止旋与 `RESET_STATS` 保半帧；客户端数上限 + `EMFILE` idle-fd 排空；Unix Socket IPC 控制面（`flock` 防多实例劫持、`0600` 权限、半包/半关闭安全）与 RTT P50/P95/P99 统计 |
| **守护进程与 IPC CLI** | `cpp/serial_diagd_main.cpp`、`cpp/serial_diag_ctl_main.cpp`、`deploy/serial-diagd.service` | `serial-diagd`（严格 `strtoll` 参数校验）、`serial-diag-ctl`（完整循环发送 + 有界接收）与生产级 `systemd` 服务配置 |
| **ARM64 交叉编译 & CI** | `cmake/toolchain-aarch64.cmake`、`.github/workflows/ci.yml` | `aarch64` CMake 工具链（显式 `Threads::Threads` 兼容旧版 ARM glibc）与 GitHub Actions 全量 QEMU CI |

### v2 一键 8 阶段回归与实测结果

```bash
python3 tests/run_v2_gateway_regression.py
```

实测验收指标（`-Wall -Wextra -Wpedantic -Werror` + ASan/UBSan 零泄漏）：
- **慢客户端背压隔离压测（800 帧突发，快/慢双 TCP 客户端并发）**：`drop-oldest` 模式下快客户端 **800/800（0 丢帧）**、慢端隔离丢弃 `616` 帧；`disconnect` 模式下快客户端 **800/800（0 丢帧）**、慢端自动断链隔离；
- **100% 异步非阻塞 IPC + 16 路并发 + 100 KB 畸形流 Fuzz**：IPC 会话以 `SOCK_NONBLOCK` 托管于 `EpollReactor`（支持半包/半关闭拼装、动态 `EPOLLOUT`、4 KB 防 OOM、`flock` 多实例防抢占与 `timerfd` 空闲剔除）；在恶意卡死 IPC 客户端挂起期间，16 路 TCP 并发广播 `320/320` 帧零卡顿、另一路半包 IPC 仅 **`0.4 ms`** 响应且卡死连接自动剔除；`104,500 B` 畸形流 Fuzz、ABA 令牌复用单测、中途 TCP RST 广播单测在 ASan/UBSan 下零崩溃零泄漏；3.0 s 持续遥测 + 30 次 IPC 查询 `VmRSS` 稳态平直在 `3.94 MiB`（后半程 0 KiB 增长）；
- **IPC 事务与 RTT 剖析**：通过 `serial-diag-ctl` 触发 6 次 PTY 混合故障 `QUERY`，实时统计 `rtt_p95 = 56.1 ms` 并精准隔离超时/迟到/重复应答；
- **零忙等与有界退出**：`strace -c` 实测 1.0 s 空闲仅 **7 次 `epoll_wait`**；`signalfd` 处理 `SIGINT` 在 ASan/LSan 下 **`15.4 ms`** 优雅退出并自动清理 `.sock`/`.lock`（0 泄漏）；
- **ARM64 交叉编译与 QEMU 真指令执行**：`aarch64-rpi3-linux-gnu-g++ 13.4.0` 编译全部目标，并通过 `qemu-aarch64-static` 在 ARM64 指令集下**真实跑通全部 7 组 C99/C++17 单元测试 + ARM64 `--replay` 回归**。
