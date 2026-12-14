# 项目一首版回归验证记录（v1.0 / D8–D11）

- **验证日期**：2026-12-13（2026-12-14 补充真实串口硬件回环实测）
- **所属分支**：`feat/protocol-diag`
- **上游基线**：`cbrake/linux-serial-test` commit `6a28493`（MIT 许可证）
- **验证边界声明**：本文档严格区分三类证据——**① 离线单元测试（ASan）**、**② Linux 伪终端（`socat` PTY）故障注入回归**、**③ 真实物理串口硬件回环（USB 转 TTL `/dev/ttyACM0`，115200 波特率）**。PTY 模拟不替代真实串口，硬件回环仅验证单板自发自收与物理层分片，双机联调留待 D16 STM32F103C8T6 实测。

---

## 1. 上游代码与个人新增划分

| 类别 | 文件 | 说明 |
| --- | --- | --- |
| 上游基线 | `linux-serial-test.c`（原始串口收发/统计/参数解析框架）、`CMakeLists.txt`、`LICENSES/` | 保持默认模式行为 100% 兼容 |
| 个人新增（核心模块） | `crc16.h` / `crc16.c`、`protocol.h` / `protocol.c`、`docs/protocol.md` | 自定义二进制帧协议规范、CRC-16/CCITT-FALSE、逐字段大端编解码、5 状态增量解析器、流结束截断收口 `proto_parser_finish()` |
| 个人最小侵入集成 | `linux-serial-test.c`（`--proto` 分流）、`CMakeLists.txt` | 新增 `--proto` 独立模式、模拟电源遥测发送、增量字节流接收解码（`TELEMETRY` / `QUERY` / `RESPONSE`）与 6 项协议统计输出 |
| 个人新增（测试与固定样例） | `tests/test_crc16.c`、`tests/test_protocol.c`、`tests/test_parser.c`、`tests/gen_fault_cases.c`、`tests/fixtures/01_*.bin` ~ `05_*.bin` | 严格警告 + ASan 单元测试与 5 组可复现二进制故障样本 |

---

## 2. 分片与截断的判定约定

1. **分片（Fragmentation）不是错误**：Linux 串口 / PTY 的 `read()` 是无帧边界的字节流，单帧跨多次 `read()` 到达属于正常现象，解析器持续保留拼包状态，**绝不在单次 `read()` 未读满时误报截断**。
2. **截断 / 残缺帧（Truncation）判定时机**：仅在**输入流 / 接收会话结束**（`main()` 退出 `poll()` 主循环后、最终统计输出前）调用 `proto_parser_finish()`；若此时解析器不处于空闲态 `PROTO_STATE_WAIT_SOF1`，计 `truncated_frames++` 并复位为空闲态（重复调用不重复计数）。
3. **避坑约束**：不将 `proto_parser_finish()` 放入 `dump_serial_port_stats()` 内部，避免启用 `-s`（每 5 秒周期统计）时误杀正在分片到达的合法帧。

---

## 3. 构建与单元测试回归（`-Wall -Wextra -Werror -g -fsanitize=address`）

执行目录：`linux-serial-test/`

```bash
cmake -S . -B build && cmake --build build
gcc -Wall -Wextra -Werror -g -fsanitize=address -I. crc16.c tests/test_crc16.c -o build/test_crc16 && ./build/test_crc16
gcc -Wall -Wextra -Werror -g -fsanitize=address -I. crc16.c protocol.c tests/test_protocol.c -o build/test_protocol && ./build/test_protocol
gcc -Wall -Wextra -Werror -g -fsanitize=address -I. crc16.c protocol.c tests/test_parser.c -o build/test_parser && ./build/test_parser
```

**实测结果**：
- `linux-serial-test`：零警告构建成功。
- `test_crc16`：`"123456789"` → `0x29B1`（标准向量通过），样例报文 CRC → `0x19C7`。
- `test_protocol`：`ALL protocol tests PASSED!`（大端逐字段编解码、负温度补码、边界与非法参数防御）。
- `test_parser`：`ALL parser tests PASSED! (8/8 suites)`（覆盖任意分片一致性、多帧粘包、垃圾前缀与连续 `AA AA 55` 重同步、坏版本/坏长度/坏 CRC 恢复、256 B 最大载荷与 `NULL` 防御、以及流结束截断检测与幂等复位）。

---

## 4. 固定故障样例生成与 PTY 注入对照表

### 4.1 重新生成 5 组 `.bin` 样例（可选，文件已入库）

```bash
gcc -Wall -Wextra -Werror -g -fsanitize=address -I. crc16.c protocol.c tests/gen_fault_cases.c -o build/gen_fault_cases
./build/gen_fault_cases
```

### 4.2 拉起 `socat` 虚拟串口对

```bash
socat -d -d pty,raw,echo=0 pty,raw,echo=0
```

记下输出的两个端点（下文记作 `/dev/pts/RX` 与 `/dev/pts/TX`）。接收端统一运行：

```bash
./build/linux-serial-test -p /dev/pts/RX -m -n -t -D raw --proto -i 3
```

### 4.3 5 组故障注入命令、预期与实际结果对照

| 用例 | 输入文件（大小） | 注入端命令（向 `/dev/pts/TX` 写入） | 预期 `proto stats` | 实测 `proto stats` 与关键输出 | 结论 |
| --- | --- | --- | --- | --- | --- |
| **01 正常多帧粘包** | `tests/fixtures/01_normal_multi.bin`（39 B） | `cat tests/fixtures/01_normal_multi.bin > /dev/pts/TX` | `valid=3, garbage=0, bad_ver=0, bad_len=0, crc_err=0, truncated=0` | `rx=39`；依次输出 `seq=0 (12000 mV, 1500 mA, 36.5 C, P=18.00 W)`、`seq=1 QUERY (0 bytes)`、`seq=2 (5000 mV, 200 mA, -5.5 C, P=1.00 W)`；`valid=3`, 其余全 `0`，`exit=0` | ✅ 通过 |
| **02 分片慢发（3 B / 80 ms）** | `tests/fixtures/02_fragmented.bin`（30 B） | `python3 -c 'import time; d=open("tests/fixtures/02_fragmented.bin","rb").read(); f=open("/dev/pts/TX","wb",buffering=0); [(f.write(d[i:i+3]), time.sleep(0.08)) for i in range(0,len(d),3)]'` | `valid=2, garbage=0, bad_ver=0, bad_len=0, crc_err=0, truncated=0` | 接收端分 10 次 `read()`（每次 3 B），凑满 15 B / 30 B 分别解出 `seq=10 (P=19.36 W)` 与 `seq=11 (P=20.74 W)`；`rx=30`, `valid=2`, 其余全 `0`，`exit=0` | ✅ 通过 |
| **03 垃圾前缀 + 坏 CRC + 恢复** | `tests/fixtures/03_garbage_badcrc_recover.bin`（37 B） | `cat tests/fixtures/03_garbage_badcrc_recover.bin > /dev/pts/TX` | `valid=1, garbage=7, bad_ver=0, bad_len=0, crc_err=1, truncated=0` | `rx=37`；丢弃 7 B 垃圾（含 `AA 33 AA AA` 假头）、拒收 1 帧 1-bit 翻转坏 CRC，恢复解出 `seq=20 (P=16.25 W)`；`valid=1, garbage=7, crc_err=1`, 其余全 `0`，`exit=0` | ✅ 通过 |
| **04 坏版本 + 超长载荷 + 恢复** | `tests/fixtures/04_bad_ver_and_len.bin`（29 B） | `cat tests/fixtures/04_bad_ver_and_len.bin > /dev/pts/TX` | `valid=1, garbage=0, bad_ver=1, bad_len=1, crc_err=0, truncated=0` | `rx=29`；拒收 `VER=0x99` 与 `LEN=257 (>256)` 两个非法头，恢复解出 `seq=30 (P=19.04 W)`；`valid=1, bad_ver=1, bad_len=1`, 其余全 `0`，`exit=0` | ✅ 通过 |
| **05 好帧 + 末尾残缺截断** | `tests/fixtures/05_truncated_tail.bin`（24 B） | `cat tests/fixtures/05_truncated_tail.bin > /dev/pts/TX` | `valid=1, garbage=0, bad_ver=0, bad_len=0, crc_err=0, truncated=1` | `rx=24`；解出 `seq=40 (P=18.00 W)`，末尾 9 B 残缺帧在会话结束结算报 `truncated=1`；`valid=1, truncated=1`, 其余全 `0`，`exit=0` | ✅ 通过 |

---

## 5. 上游默认模式兼容性回归（不加 `--proto`）

```bash
# 接收端
./build/linux-serial-test -p /dev/pts/RX -b 115200 -m -n -t -i 3
# 发送端
./build/linux-serial-test -p /dev/pts/TX -b 115200 -m -n -r -w 64 -a 400 -o 2
```

**实测结果**：发送端 `tx=128`，接收端 `rx=128, rx err=0`，两端 `exit=0`，确认上游原生模式零回归破坏。

---

## 6. 真实物理串口硬件回环实测（USB 转 TTL `/dev/ttyACM0`，与 PTY 独立记录）

- **硬件与驱动**：USB 转 TTL 模块（`lsusb`: `ID 0843:5740 FIREPHX USB SER`），Ubuntu 内核自带 `cdc_acm` 驱动自动识别为 `/dev/ttyACM0`（权限 `crw-rw---- root:dialout`，通过 `sudo usermod -aG dialout $USER` 授权，未使用 `chmod 777`）。
- **物理接线**：单根杜邦线短接模块 `TXD ↔ RXD`（`5V / 3V3 / GND` 悬空，未接 STM32）。
- **执行命令**（目录：`linux-serial-test/`）：
  ```bash
  ./build/linux-serial-test -p /dev/ttyACM0 -b 115200 -m -n -f -T -D raw --proto -a 500 -o 3 -i 5
  ```
- **实测输出摘要**：
  - 连续发送并回环接收 `seq=0..3` 共 **4 帧 / 60 字节**：
    - `seq=0`：`V=12000 mV, I=1500 mA, T=36.5 C, P=18.00 W`
    - `seq=1`：`V=12050 mV, I=1600 mA, T=26.5 C, P=19.28 W`
    - `seq=2`：`V=12100 mV, I=1700 mA, T=16.5 C, P=20.57 W`
    - `seq=3`：`V=12150 mV, I=1800 mA, T=6.5 C, P=21.87 W`
  - 最终统计：
    ```text
    /dev/ttyACM0: count for this session: rx=60, tx=60, rx err=0
    /dev/ttyACM0: proto stats: valid=4, garbage=0, bad_ver=0, bad_len=0, crc_err=0, truncated=0
    [EXIT CODE] 0
    ```
- **关键真实硬件现象**：在 `115200` 波特率下每字节物理传输约 87 μs，单次 `write()` 发出的 15 字节在接收端自然被拆成了 **15 次单字节 `read()`**（总计 60 次 1 字节读取）；增量状态机跨全部 60 次分片读取零误报拼齐 4 帧，直观印证了字节流分片解析与“单次 `read()` 未满不判截断”设计的必要性。

---

## 7. 尚未覆盖项（留待后续阶段）

- **通信可靠性与诊断进阶（D12–D16）**：非阻塞短写缓存续发、`CLOCK_MONOTONIC` 请求超时与迟到/重复应答识别、分类诊断报告、自动回归脚本与 STM32F103C8T6 最小串口联调。
