# 项目一精学手册：核心原理、避坑点与 5 分钟面试讲解定稿

> **适用对象**：配合 [README.md](../README.md) 与源码使用，帮助你用最短时间吃透**Linux 设备通信故障复现与协议诊断工具**的全部底层原理、工程取舍与面试高频追问。

---

## 一、先看懂项目全貌（1 张架构图 + 5 个核心文件）

项目基于上游 `cbrake/linux-serial-test`（commit `6a28493`，MIT 协议），**保留上游默认串口测试模式 100% 兼容**，通过最小侵入式分流（`--proto` / `--proto-req` / `--replay`）新增 5 个高内聚纯 C 模块：

```text
                ┌──────────────────────────────────────────────────────┐
                │          linux-serial-test.c (主入口 & poll 事件循环)   │
                │  CLI解析 · sigaction · CLOCK_MONOTONIC · raw抓取/回放 │
                └───────┬───────────────┬───────────────┬──────────────┘
                        │               │               │
          ┌─────────────▼──┐     ┌──────▼───────┐  ┌────▼─────────────┐
          │   proto_io.c   │     │ proto_txn.c  │  │   proto_diag.c   │
          │ 非阻塞TX缓冲续发│     │ 单在途事务FSM│  │ 分类诊断/JSON/回放│
          │ 短写/EAGAIN/   │     │ 截止时间/RTT │  │ 离线确定性重放    │
          │ EINTR 可注入写 │     │ 迟到/重复判别│  └────────┬─────────┘
          └───────┬────────┘     └──────────────┘           │
                  │                                         │
          ┌───────▼─────────────────────────────────────────▼──────────┐
          │                 protocol.c + crc16.c (纯协议层，零OS依赖)    │
          │  大端逐字段编解码 · CRC-16/CCITT-FALSE · 5状态增量流解析器   │
          └────────────────────────────────────────────────────────────┘
```

### 按这个顺序读源码（总计不到 800 行核心自研 C 代码，1 小时即可读通）

| 阅读顺序 | 文件 | 看什么（重点） |
| --- | --- | --- |
| 1 | `docs/protocol.md` + `crc16.c` | 7 字段二进制帧格式、大端字节序、CRC-16/CCITT-FALSE 参数与覆盖范围 |
| 2 | `protocol.h` + `protocol.c` | 逐字段大端编解码、5 状态增量解析器 `proto_parser_feed_byte()`、流结束截断收口 `proto_parser_finish()` |
| 3 | `proto_io.h` + `proto_io.c` | 非阻塞发送待发缓冲区（`buf/len/offset`）、短写续发、`EAGAIN`/`EINTR` 处理、可注入写回调 `proto_write_fn` |
| 4 | `proto_txn.h` + `proto_txn.c` | 单在途请求状态机、`seq_state[256]` 序号历史表、超时/迟到/重复/无关 4 分类、`proto_txn_next_timeout_ms()` |
| 5 | `linux-serial-test.c`（搜索 `_cl_proto`）+ `proto_diag.c` | `poll()` 动态挂摘 `POLLOUT`、`CLOCK_MONOTONIC` 多超时裁剪、`POLLIN` 先于 `POLLHUP`、JSON 报告与 `--replay` |

---

## 二、面试必考的 10 个核心原理与避坑点（逐条吃透）

### 坑点 1：为什么禁止直接 `write(fd, &struct, sizeof(struct))`？
- **原因**：
  1. **结构体内存对齐（Padding）**：不同编译器/架构（如 x86_64 vs ARM Cortex-M）在结构体字段间插入的填充字节可能不同，内存布局不可移植。
  2. **大小端（Endianness）**：x86/多数 ARM 默认小端，协议规定网络字节序（大端，高字节在前），必须显式移位拆装。
  3. **有符号数转换**：温度 `temp_deci_c` 是 `int16_t`（可为负，如 `-5.5℃ = -55`），编码时先转 `uint16_t` 再做右移，避免 C 语言对负数右移的**实现定义行为（Implementation-Defined Behavior）**。
- **代码对应**：`protocol.c` 中 `proto_encode_telemetry()` / `proto_decode_telemetry()` 逐字节移位拼装。

### 坑点 2：为什么串口/PTY 接收必须用“增量字节流状态机”，不能一次 `read()` 当一帧？
- **原因**：Linux 串口、PTY、TCP 都是**无消息边界的字节流**。单次 `read()` 可能只读到半帧（分片），也可能一次读到 3 帧（粘包），还可能夹杂上电垃圾字节。
- **真实硬件实测证据**：我们在真实 USB 转 TTL（`/dev/ttyACM0`，115200 bps）硬件回环实测时，发送端 1 次 `write()` 发出 15 字节，接收端因每字节物理传输约 87 μs，被内核自然拆成了 **15 次单字节 `read()`**。状态机跨 60 次单字节读取零误报拼齐 4 帧。
- **关键边界 1（`AA AA 55` 重同步陷阱）**：在 `WAIT_SOF2` 状态如果又收到 `0xAA`，不能退回 `WAIT_SOF1` 扔掉，必须把前一个 `0xAA` 计为 1 字节垃圾、保留当前 `0xAA` 停留在 `WAIT_SOF2`，否则遇到 `AA AA 55 ...` 会漏掉紧随其后的合法帧！
- **关键边界 2（分片 vs 截断）**：
  - **分片不是错误**：单次 `read()` 没凑齐一帧绝对不能报错。
  - **截断只在流结束判定**：退出主循环（或离线文件 EOF）时才调 `proto_parser_finish()`，若状态机不在 `WAIT_SOF1` 才计 `truncated_frames++` 并幂等复位。切忌放在周期统计 `-s` 里，否则会误杀正在到达的合法分片帧。

### 坑点 3：CRC-16/CCITT-FALSE 参数与覆盖范围为什么这样选？
- 参数：多项式 `0x1021`、初值 `0xFFFF`、`RefIn=false`、`RefOut=false`、`XorOut=0x0000`，标准验收向量 ASCII `"123456789"` → `0x29B1`。
- 覆盖范围：`VER` 到 `PAYLOAD` 末尾（偏移 `2 .. 6+LEN`），**不含 `SOF`（固定常量）和 `CRC16` 本身**，能检测长度字段、序号、类型与载荷的任意单比特/突发翻转。

### 坑点 4：`poll()` 水平触发（Level-Triggered）为什么会引发 `POLLOUT` 忙等？怎么治的？
- **现象（真实 `strace -c` 证据）**：改造前用 `--proto -a 500 -o 2`（2 秒只发 2 帧 / 30 字节），`poll()` 被疯狂空转调用 **57,250 次**（占系统调用总耗时 **99.83%**）。
- **根因**：`poll()` 是水平触发的。只要 `events` 里挂着 `POLLOUT`，且串口/PTY 内核发送缓冲区有空位（几乎永远有空位），`poll()` 会在微秒级**立刻返回**，完全不会休眠到 `timeout`！
- **正确做法（`linux-serial-test.c` 主循环）**：
  - **有半截待发帧（`proto_tx_has_pending`）**：必须挂 `POLLOUT` 立即续发；
  - **处于等待应答（`WAITING_RSP`）或未到发送间隔（`_cl_tx_delay`）**：**必须摘掉 `POLLOUT`**（`events &= ~POLLOUT`），同时把 `poll_timeout_ms` 裁剪为剩余等待毫秒数，让内核把进程挂起休眠。
- **改造后效果**：
  - 遥测模式（`--proto -a 500 -o 2`）：`poll()` 从 **57,250 次 → 5 次**（下降 **11,450 倍**）。
  - 请求-应答模式（`--proto-req --rsp-timeout 300 --req-count 2 -a 100`，静默对端 ~700 ms）：全程仅 **5 次 `poll()`**，零忙等。

### 坑点 5：非阻塞 `O_NONBLOCK` 下的短写、`EAGAIN`/`EWOULDBLOCK`、`EINTR` 怎么处理？
- **短写（`0 < n < remaining`）**：内核发缓冲快满时 `write()` 只吃进去一部分字节。绝不能 `while` 忙等死写，也不能丢弃剩余字节覆盖新帧！`proto_io.c` 保留 `buf / len / offset`，记 `short_writes++` 返回 `PROTO_TX_PENDING`，下次 `POLLOUT` 从 `buf + offset` 续发；未发完前 `proto_tx_load()` 拒绝覆盖。
- **`EAGAIN` / `EWOULDBLOCK`**：发送/接收缓冲暂时不可用，**不是错误**。注意 Linux 上二者宏值相同，**必须用 `if (errno == EAGAIN || errno == EWOULDBLOCK)`，不能放进同一个 `switch` 的两个 `case`**（否则编译报错 duplicate case）。
- **`EINTR`**：系统调用被信号（如 `SIGINT`）打断。
  - `read()` 遇到 `EINTR`：计数并检查 `!sigint_received` 后重试；`proto_tx_flush()` 内部 `write()` 遇 `EINTR` 计数后重试，保持非阻塞单次排空；
  - `poll()` 遇到 `EINTR`（Linux 上即使设了 `SA_RESTART` 也不会自动重启 `poll()`）：计 `poll_eintr++`，若 `sigint_received` 置位则优雅跳出主循环，不打印误导性的 `perror("poll()")`。

### 坑点 6：为什么必须用 `CLOCK_MONOTONIC` 算截止时间（Deadline），顺手修了上游什么 Bug？
- **为什么不用 `CLOCK_REALTIME` / `gettimeofday()`**：墙上时间会受 NTP 校时或手动改时间影响而**向前跳或倒退**，会导致超时提前误判或卡死。`CLOCK_MONOTONIC` 单调递增，不受系统改时间影响。
- **截止时间写法**：统一换算为 `int64_t` 毫秒时间戳 `deadline_ms = sent_at_ms + timeout_ms`，判超时用 `now_ms >= deadline_ms`，喂给 `poll()` 的剩余毫秒数直接是 `deadline_ms - now_ms`（多路定时器取最小值裁剪 `poll_timeout_ms`）。
- **修掉的上游真实 Bug**：原版 `linux-serial-test.c` 的 `-o` / `-i` 用整秒差 `current.tv_sec - start_time.tv_sec` 判断。如果程序在某秒的第 700 ms 启动，睡满 `-a 400` ms 就跨秒了，`diff_s == 1` 会提前终止导致 `-o 1 -a 400` 偶发 `tx=0`。我们在 `--proto` 模式下全面改用 `CLOCK_MONOTONIC` 毫秒差后，连续移相复测 100% 稳定。

### 坑点 7：如何严格区分“正常 / 迟到 / 重复 / 无关”应答，保证旧应答绝不误完成新请求？
- **核心设计（`proto_txn.c`）**：
  1. **单在途状态机**：只有 `IDLE` 和 `WAITING_RSP` 两个状态，记录唯一 `pending_seq` 和 `deadline_ms`。未完成前禁止发新请求。
  2. **何时启动超时计时？**：必须在 `proto_tx_flush()` 返回 `PROTO_TX_COMPLETE`（整帧真正交给内核）时调 `proto_txn_start_request()`，**而不是在 `proto_tx_load()` 时**（若发生短写/背压，请求还没发出去就开始算对端超时是不合理的）。
  3. **256 字节序号历史表 `seq_state[256]`**（零 `malloc`、$O(1)$ 查找，状态：`UNUSED / INFLIGHT / COMPLETED / TIMED_OUT`）：
     - 先判超时（`proto_txn_check_timeout`），再判应答：哪怕回复刚好卡在 `deadline_ms` 之后到达，也会先结转超时再归入 **迟到（LATE）**；
     - 只有 `state == WAITING_RSP && seq == pending_seq` 才算 **正常匹配（MATCHED）**，记录 RTT 并切回 `IDLE`；
     - 其余情况只查 `seq_state[seq]` 做分类（`TIMED_OUT → LATE` 并改标 `COMPLETED` 防止二次到达重复记迟到；`COMPLETED → DUPLICATE`；`UNUSED → UNEXPECTED`），**严禁修改 `txn->state` 和 `pending_seq`**——因此旧请求 `seq=1` 的迟到包在等待 `seq=2` 时到达，绝不会误完成 `seq=2`！

### 坑点 8：对端断开（`POLLHUP`）、`SIGINT` 与资源释放有哪些隐藏坑？
1. **`POLLIN` 必须排在 `POLLHUP` 之前处理，且挂断时要排空读缓冲**：对端发完最后一帧立即关断连接，内核常在同一次 `poll()` 同时置 `POLLIN | POLLERR | POLLHUP`（`revents=0x19`）或 `POLLIN | POLLHUP`（`0x11`）。先读后断才能避免丢最后一帧。
2. **Linux PTY 挂断后 `read()` 返回 `-1` 且 `errno == EIO`**：这是 Linux PTY 驱动的正常挂断语义，结合 `POLLHUP` 静默收口，不误报系统故障。
3. **信号处理安全（`sigaction` + `_exit`）**：用 `sigaction()` 且 `sa_flags = 0`（禁用 `SA_RESTART`）保证 `poll`/`read`/`write` 立即响应 `SIGINT`/`SIGTERM`；信号处理函数只改 `volatile sig_atomic_t`，紧急强退用异步信号安全的 `_exit()` 而非 `exit()`。
4. **退出别被 `tcdrain()` 卡死 + `atexit` 防护**：对端挂断或 `SIGINT` 退出时跳过 `tcdrain(_fd)`；`exit_handler()` 仅在 `_fd >= 0` 时调用 `tcflush` / `flock(LOCK_UN)` / `close` 并重置 `_fd = -1`，释放所有 `strdup`/`malloc` 路径与 `_save_raw_fp`，在 ASan/LSan 下实现 **0 字节内存泄漏**。

### 坑点 9：为什么把 `write` 和时钟做成“依赖注入”？怎么证明质量？
- `proto_io.c` 注入 `proto_write_fn` 回调（真实运行传 `NULL` 走系统 `write()`，单测 `test_proto_io.c` 分别精确构造“4+4+4+3 连续短写”、“写 5B → `EAGAIN` → `EWOULDBLOCK` → `0` → 写完 10B”、“两次 `EINTR` 后写完 15B”，另配真实 Linux `O_NONBLOCK pipe()` 写满 64 KB 触发真内核 `EAGAIN`）。
- `proto_txn.c` 注入 `int64_t now_ms` 虚拟时间戳（单测毫秒级精确扫过 `deadline - 1`、`deadline`、256 序号回绕，零 `sleep()` 抖动）。
- 全量 6 组 C 单测 + 完整 `linux-serial-test` 端到端回归全部在 **`-Wall -Wextra -Werror` + ASan + UBSan** 下跑通零告警。

### 坑点 10：怎么把“故障复现”做成闭环？（`--save-raw` + `--replay` + JSON 诊断报告）
- 线上或 PTY 复现故障时加 `--save-raw capture.bin --report live.json`，程序把收到的原始字节原封不动落盘并产出分类诊断报告；
- 事后脱离串口和 `socat`，执行 `./build/linux-serial-test --replay capture.bin --replay-chunk 3 --report replay.json`，可按任意分片大小 100% 确定性重放并复现完全一致的解析诊断统计。
- **重要边界声明**：诊断报告只报告**观测到的协议/IO 现象**（如 `crc_errors`、`timeouts`、`late_responses`、`peer_hangup`），不凭单一超时或 CRC 错误武断推断物理线路故障；同时严格区分 **PTY 模拟回归** 与 **真实串口硬件回环（`/dev/ttyACM0`）** 两类证据。

---

## 三、5 分钟项目讲解定稿（v1 + v2 完整演进版，面试直接按此结构讲）

> **时间分配**：背景与双层架构（45s）→ v1 协议核与 `strace` 消忙等（1m30s）→ v2 C++17 `epoll` 网关与异步安全加固（1m45s）→ Fuzz / ARM64 QEMU 实测与延伸（1m）。

1. **背景与双层架构（45 秒）**
   > “我基于开源 `linux-serial-test` 做了 **Linux 设备通信协议诊断工具与 C++17 `epoll`/IPC 远程守护网关**。原工具只能发递增字节测物理连通性，缺乏帧协议、事务超时和远程多端并发观测。我在保持上游默认模式 100% 兼容的前提下，设计了**‘底层纯 C99 零依赖协议核（v1，可无缝移植 MCU/RTOS，零 `_Z` 符号污染）+ 上层现代 C++17 单线程 `epoll` 守护网关（v2）’**的双层工业架构。”

2. **v1 纯 C99 协议核与 I/O 诊断难点（1 分 30 秒）**
   - **字节流解析与真机分片**：“串口和 TCP 都是无边界字节流，不能直接发 C `struct`。我定义了 7 字段大端帧与 CRC-16/CCITT-FALSE，用 5 状态增量机逐字节拼包——在真实 USB-TTL（`/dev/ttyACM0`, 115200 bps）回环实测时，15 字节帧被拆成 15 次单字节 `read()`，跨 60 次读取零误报拼齐 4 帧；专门处理了 `AA AA 55` 假帧头重同步，并严格把截断判定收口到流结束 `proto_parser_finish()`。”
   - **根治 `POLLOUT` 水平触发忙等 & 单调时钟事务**：“早期用 `strace -c` 发现 2 秒空等期 `poll()` 被狂调 **57,250 次**（占 99.83% 系统调用耗时），根因是一直挂着 `POLLOUT` 而发送缓冲常可写；改成仅在短写残余或发帧时按需挂 `POLLOUT` 并裁剪剩余超时休眠后，直接降到 **5 次**。事务超时全走 `CLOCK_MONOTONIC` + `seq_state[256]` 序号表，保证迟到旧包绝不误完成新请求，且退出时先排空 `POLLIN` 再判 `POLLHUP` 防丢末帧。”

3. **v2 C++17 `epoll` 守护网关与并发/边界加固（1 分 45 秒）**
   - **统一事件循环与防 ABA 漏洞**：“v2 的 `serial-diagd` 用 RAII `UniqueFd` 和单线程 `epoll` 统管串口、多路 TCP、Unix IPC、`timerfd` 和 `signalfd`，1 秒空闲仅 **7 次 `epoll_wait`**，`SIGINT` **15.4 ms** 零泄漏退出。针对同一批就绪事件里 `close(fd)` 后 `accept()` 立即复用同一数字 fd 的经典隐患，我往 `ev.data.u64` 塞入 64 位单调递增 `generation token` 彻底根治 ABA 误派发，并用 `isatty()` 修掉了 Linux TTY `VMIN=0` 无数据返回 `0` 被误判成 EOF 断线的真坑。”
   - **慢客户端背压隔离 & 100% 异步非阻塞 IPC**：“多 TCP 广播用 Observer + Strategy 隔离每连接有界写缓冲（保队头已发半帧完整、广播遍历延迟擦除防 `unordered_map` 迭代器 UAF、预留 `/dev/null` `idle_fd_` 防 `EMFILE` 死循环），800 帧突发压测快端 **800/800 零丢帧**；Unix IPC 控制面带 `flock` 单实例防劫持、`0600` 权限、4 KB 上限和空闲剔除，即使恶意端发半包卡死，另一路半包仍 **0.4 ms** 响应、16 路 TCP 零阻塞。”

4. **Fuzz 压测、ARM64 QEMU 真指令验证与演进方向（1 分钟）**
   > “质量上我建了 8+8 阶段自动化回归和 GitHub Actions CI，包含 `--save-raw`/`--replay` 确定性重放、**104.5 KB 畸形流 Fuzz**（`-Werror` + ASan/UBSan 零告警）、3 秒稳态 `VmRSS` 3.9 MiB 零漂移；并用 `aarch64` 工具链交叉编译，在 **QEMU `aarch64` 真指令下跑通全部 7 组 C/C++ 单测、离线重放与实时 IPC**。后续若接高吞吐全双工链路，只需把事务层单在途扩为固定窗口大小的小顶堆/时间轮滑动窗口即可。”

---

## 四、面试官高频追问 & 标准答法（10 题）

1. **Q：为什么你 v1 单机诊断工具用 `poll()`，到了 v2 远程守护网关又演进成 `epoll + timerfd + signalfd`？**
   - **答**：按真实连接规模做工程取舍：v1 命令行工具只监控**单个串口/PTY fd（`nfds = 1`）**，`poll()` 零额外内核红黑树/描述符开销、没有 $O(N)$ 扫描瓶颈，最轻量直接；而 v2 `serial-diagd` 需要同时托管串口、监听套接字、数十路并发 TCP 客户端、多路非阻塞 Unix IPC 会话以及定时器和信号，改用 `epoll` 红黑树+就绪链表实现 $O(1)$ 事件派发，配合 `timerfd`/`signalfd` 把所有异步事件统一进单线程零锁 Reactor，架构最干净且具备高并发扩展性。

2. **Q：为什么要单在途（Stop-and-Wait），如果改成并发多请求（滑动窗口）要改什么？**
   - **答**：工业/嵌入式串口多为半双工（如 RS-485）或低带宽点对点链路，单在途简单可靠、无乱序拥塞。如果要扩展为最多 $W$ 个在途请求，把单个 `pending_seq/deadline_ms` 换成容量为 $W$ 的固定数组（或按 `deadline_ms` 排序的小顶堆/时间轮），`poll()` 超时取所有在途请求里最早的 `deadline_ms - now_ms` 即可。

3. **Q：`SEQ` 只有 1 字节（0~255），连续发超过 256 个请求回绕怎么办？**
   - **答**：`proto_txn_start_request()` 在新请求复用回绕后的 `seq` 时会覆盖 `seq_state[seq] = INFLIGHT`。在单在途模式下，只要一条旧包在链路上的最大滞留时间小于 256 个请求周期，就不会冲突；如果链路极高并发或延迟极大，升级协议版本将 `SEQ` 扩成 16 位或 32 位即可（当前帧头已预留 `VER` 版本字段支持演进）。

4. **Q：为什么不在 `proto_tx_load()` 时就开启请求超时，而要等 `PROTO_TX_COMPLETE`？**
   - **答**：如果本端串口发送缓冲区满导致短写/`EAGAIN`，请求帧还没完整发给对端，此时把本地排队阻塞时间算成对端响应超时会造成误判；因此只有整帧真正发完（`PROTO_TX_COMPLETE`）才调用 `proto_txn_start_request()` 开始计时。

5. **Q：如果 `poll()` 超时返回时刚好同时收到了一帧回复（`cur_ms >= deadline_ms` 且 `POLLIN` 就绪），你怎么处理？**
   - **答**：我们在 `main()` 里以及 `proto_txn_on_response()` 内部都坚持**先判超时，再判应答**的统一口径：只要采样时间已到达或超过 `deadline_ms`，就先结转超时计数，再把该应答判为 `LATE`，避免出现“超时阈值边界既不算超时又拖慢统计”的不一致。

6. **Q：`read()` 遇到 `EAGAIN`、`0`、`EINTR`、`EIO` 分别代表什么？**
   - **答**：`EAGAIN`/`EWOULDBLOCK` 表示非阻塞模式下内核当前无数据可读，直接返回等下次 `POLLIN`；`0` 表示对端正常关闭（EOF）；`EINTR` 表示被信号中断，若未收到退出标志则重试；在 Linux PTY 上对端关闭另一端后 `read()` 常返回 `-1` 且 `errno == EIO`，配合 `POLLHUP` 按对端挂断正常退出。

7. **Q：信号处理函数里为什么只能改 `volatile sig_atomic_t`，不能调 `printf()` 或 `exit()`？**
   - **答**：信号是异步打断主程序任意指令的，`printf()` 和 `exit()` 内部持有 `stdio` 缓冲锁或执行 `atexit` 回调，不是**异步信号安全（Async-Signal-Safe）**函数，在信号处理函数里调用可能死锁或破坏堆状态。所以常规退出只递增 `volatile sig_atomic_t sigint_received`，由主循环检测并安全清理退出；连续多次 `Ctrl+C` 强制终止则调用 POSIX 异步信号安全的 `_exit()`。

8. **Q：你们是怎么验证短写和 `EAGAIN` 的？PTY 平时写 15 字节根本不会触发短写吧？**
   - **答**：是的，正常 PTY 缓冲很大，15 字节几乎不可能短写。所以我们做了两层验证：① 在 `proto_io` 里注入 `proto_write_fn` 假写回调，在 `tests/test_proto_io.c` 分别确定性验证“4+4+4+3 连续短写”、“写 5B → `EAGAIN`/`EWOULDBLOCK` → 续发 10B”与“连续 `EINTR` 重试”；② 开了真实的 Linux `O_NONBLOCK` `pipe()`，先写满约 64 KB 管道内核缓冲触发**真实内核 `EAGAIN`**，排空一部分后再验证 `proto_tx_flush()` 无字节丢失、无重复地续发完整帧。

9. **Q：诊断报告里看到 `timeouts` 或 `crc_errors` 增加，能直接报“串口线断了”或“波特率错了”吗？**
   - **答**：不能。超时可能是对端进程卡死、丢包、线断或响应过慢；CRC 错可能是波特率失配、电磁干扰或对端打包 Bug。诊断工具应客观汇报**观测到的事实计数**（`valid_frames`、`crc_errors`、`bad_len`、`timeouts`、`late_responses`、`peer_hangup` 等），并保留 `--save-raw` 原始字节供离线 `--replay` 定位根因。

10. **Q：如果面试官现场让你加一个小需求，比如“给请求加最大重传次数 `--max-retries`”怎么改？**
    - **答**：在 `proto_txn_t` 里加 `retry_count` 和 `max_retries`：发生超时时如果 `retry_count < max_retries`，不递增 `_proto_tx_seq`、不标 `TIMED_OUT`，而是用原 `pending_seq` 重装帧重发并刷新 `deadline_ms`；只有超过 `max_retries` 才真正结转为最终超时并切回 `IDLE`。整个改动局限于 `proto_txn` 和 `process_proto_write`，不影响解析器和报告框架。


---

## 五、项目一 v2 升级精学：C++17 `epoll` 守护网关、慢客户端隔离、IPC 与 ARM64

### 1. v2 架构分层（C99 零开销核心 + C++17 现代服务层）
```text
             ┌───────────────────────────────────────────────────────┐
             │  EpollReactor (epoll + timerfd + signalfd, 单线程零锁)  │
             └───────┬───────────────────┬──────────────────┬────────┘
                     │                   │                  │
        ┌────────────▼────────┐  ┌───────▼──────────┐  ┌────▼─────────────┐
        │ Serial/PTY fd       │  │ TCP Multi-Client │  │ Unix Socket IPC  │
        │ extern "C" 复用     │  │ Observer 广播 +  │  │ serial-diag-ctl  │
        │ protocol/proto_txn  │  │ Strategy 慢端隔离 │  │ STATUS/QUERY/    │
        │ (修复 TTY VMIN=0坑) │  │ 动态挂摘 EPOLLOUT│  │ SHUTDOWN + VmRSS │
        └─────────────────────┘  └──────────────────┘  └──────────────────┘
```

### 2. v2 面试必考 6 个硬核新坑点（直接对标影石/卓驭/WYZE/零零/大漠大）
1. **为什么同时用 `epoll` + `timerfd` + `signalfd`？** 利用 Linux “一切皆文件”思想，将定时器超时和 `SIGINT/SIGTERM` 统一转为同步可读事件，避开异步信号安全限制；`strace -c` 实测 1 s 空闲仅 **6–7 次 `epoll_wait`**，`signalfd` 收到 `SIGINT` 后 **`15.4 ms`** 优雅落盘并 RAII 清理 `.sock`/`.lock`（退出前排空残留 `signalfd` 并仅解除本实例屏蔽的信号）。
2. **实测踩过的 Linux 串口经典大坑（TTY `VMIN=0, VTIME=0`）**：在普通 socket/pipe 上 `read() == 0` 代表对端关闭 EOF；但在 Linux TTY/PTY 设 `VMIN=0, VTIME=0` 后，读缓冲排空时 `read()` 同样返回 `0`（不返回 `-1/EAGAIN`）！我们在 `start()` 用 `isatty()` 区分设备类型，TTY 下 `read()==0` 视为排空返回，真实挂断看 `EPOLLHUP` 或非 `EAGAIN`/`EINTR` 读错（如 `EIO`/`ENODEV`/`ENXIO`）。
3. **慢客户端背压隔离（Strategy 模式 + 保半帧完整性 + 延迟擦除防 UAF）**：每个 TCP 客户端独立有界发送缓冲与 `front_offset`，动态挂摘 `EPOLLOUT` + `MSG_NOSIGNAL` 防 `SIGPIPE` 杀进程；满缓冲时按策略执行 `drop-oldest`（若队头已发半截 `front_offset > 0` 绝不丢队头，防破坏 TCP 字节流）或 `disconnect`。广播遍历 `tcp_clients_` 期间通过 `defer_close=true` 延迟移除中途 RST 断开的客户端，杜绝 `std::unordered_map` 迭代器失效（UAF）；压测实测快客户端 **800/800 零丢帧**，慢客户端被精准隔离。
4. **`EpollReactor` 64 位 generation token 防 ABA 误派发 & `EMFILE` 止旋**：`epoll_wait` 单批次就绪事件里若前一个回调 `close(fd)` 后 `accept4()` 立即复用同一整型 fd 号，传统按 `ev.data.fd` 查找会把旧 fd 的残留挂断事件误派给新连接！我们在 `ev.data.u64` 中写入单调递增 64 位 `token` 彻底根治 ABA；同时限制最大客户端数并预留 `/dev/null` `idle_fd_` 防止水平触发 `EMFILE` 100% CPU 死循环。
5. **100% 异步非阻塞 IPC + `flock` 多实例防劫持 + ARM64 QEMU 真实执行**：IPC 会话彻底非阻塞接入 `EpollReactor`（半包/半关闭 `SHUT_WR` 安全回包、4 KB 防 OOM、动态 `EPOLLOUT`、`timerfd` 空闲剔除），绑定前先对 `<sock>.lock` 加 `flock(LOCK_EX | LOCK_NB)` 防止双实例 `unlink()` 劫持线上套接字并 `chmod 0600`；实测卡死 IPC 挂起期间另一路半包 IPC 仅 **`0.4 ms`** 响应；`104.5 KB` 畸形流 Fuzz 零崩溃；在 `qemu-aarch64-static` 下真实执行全部 **7 组 ARM64 C99/C++17 单元测试 + ARM64 `--replay`**（并实测暴露且修复了旧版 ARM glibc 需显式链接 `Threads::Threads` 的工程坑）。
6. **C++17 RAII 与跨语言边界**：`UniqueFd` 禁拷贝仅移动（Rule of Five + 自复位防护 + `std::exchange`）杜绝 double-close；C 头文件统一加 `extern "C"` 防 C++ name mangling 链接错；处理 x86_64 `struct epoll_event` 的 `__attribute__((packed))` 字段先按值拷贝再入容器；`RESET_STATS` 仅清零统计字段不破坏串口半帧解析状态。
