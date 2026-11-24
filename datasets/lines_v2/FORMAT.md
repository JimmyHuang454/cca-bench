# Lines v2 逐槽位链路轨迹格式规范（`datasets/lines_v2/`）

`datasets/lines_v2/` 存放供 **ns-3**（`tcp-trace-bench --profile=lines_v2 --lineFile=...`）与 **实地链路采集系统（`tool/`）** 使用的**新一代逐槽位（Slot-Level）纯数字全双工链路轨迹**。

> **与旧版 `datasets/lines/`（v1）的关系**：
> 旧版 `datasets/lines/`（`--profile=lines`）完整保留、不做任何破坏性修改；`datasets/lines_v2/`（`--profile=lines_v2`）是一套完全独立、面向毫秒内多批次包级精细控制与实地测量落盘的现代规范。

---

## 一、核心设计特性

1. **纯数字、零单位后缀（Strictly Unitless Numbers）**：
   - 所有数值单元格仅允许填写**纯数字（整数或小数）**，严禁携带 `ms`、`s`、`mbps`、`kbps`、`kb`、`%` 等任何字母单位后缀。
2. **统一以“标准数据包数（Packets，1 包 = 1500 Bytes）”为容量与队列量纲**：
   - `cap` / `up_cap` / `down_cap` 表示每毫秒发放的 **1500 B 数据包槽位数**（`1` = `1500 B/ms` = `12 Mbps`）；
   - `queue` / `up_queue` / `down_queue` 表示瓶颈缓冲区可容纳的 **1500 B 数据包个数**（`100` = `150,000 Bytes`）。
3. **支持同毫秒多行（`t_i >= t_{i-1}`）逐批次槽位控制**：
   - 同一毫秒 `time` 可连续书写多行，按行出现顺序向该毫秒的**发包槽位队列（Slot FIFO）**注入具有不同延迟或丢包属性的数据包批次。
   - 例如在第 `1 ms` 写三行 `(cap=2, delay=20)`、`(cap=1, delay=30)`、`(cap=1, delay=-1)`，即可精确控制第 `1 ms` 的前 2 个包延迟 20 ms、第 3 个包延迟 30 ms、第 4 个包直接丢弃。
4. **`delay = -1` 表达丢包槽位，空单元格 `""` 延续上一有效状态**：
   - 当 `delay == -1` 时，代表该行槽位为**丢包槽位（Drop Slot）**，消耗该槽位的数据包直接被丢弃，且**不覆盖该方向记住的上一条有效延迟（`last_valid_delay >= 0`）**；
   - 当 `delay` 留空 `""` 时，数据包正常放行，单向传播延迟**自动延续该方向上一条 `>= 0` 的有效延迟**。
5. **动态瓶颈队列（Dynamic `queue`）与软/硬断流统一表达**：
   - `queue` 可在任意毫秒动态调整；当 `queue` 缩小时，当前已入队超出新上限 `queue * 1500` 字节的队尾数据包立即被截断丢弃（Shrink Drop）；
   - 当 `cap = 0` 且 `queue` 保持正数时，表现为**无线层软切换缓存（Hold 模式）**；当 `cap = 0` 且 `queue = 0` 时，队列立即清空（Flush），表现为**硬断网丢包（Drop 模式）**。

---

## 二、目录组织与文件命名

与 `datasets/lines/` 相同，`datasets/lines_v2/` 支持两种标准 CSV 组织方式：

1. **平铺单文件形式（推荐，采集 Server 自动落盘默认形态）**：
   ```text
   datasets/lines_v2/<数据集>/<场景名>.csv
   ```
2. **目录单文件形式（附带独立 `README.md` 的场景）**：
   ```text
   datasets/lines_v2/<数据集>/<场景名>/
     line.csv
     README.md
   ```

- **流量方向定义**：**TCP 数据包固定走上行（`up_cap` / `up_delay` / `up_queue`）**，**TCP ACK 固定走下行（`down_cap` / `down_delay` / `down_queue`）**；链路基础 RTT 为上下行单向基础传播延迟之和。

---

## 三、标准 CSV 列定义（11 个标准列名，纯数字）

第一条非注释有效行必须是表头（UTF-8 编码，英文逗号 `,` 分隔，列名不区分大小写，列顺序任意）：

| 列名 | 必填/可选 | 纯数字类型与范围 | 固定物理量纲与语义 |
| :--- | :--- | :--- | :--- |
| **`time`** | **必填** | 非负整数 `0 <= t <= 10^12` | **毫秒时间戳（`ms`）**。首行必须 `time == 0`，后续行满足**非递减（`t_i >= t_{i-1}`）**，末行 `t = end_ms > 0` 标定结束时刻。 |
| **`cap`** | 容量列 | 非负数字 `0 <= v <= 100000` | 上下行**通用**发包槽位数（单位：`1500 B packets`）。当同行未填 `up_cap` / `down_cap` 时作为回落值。 |
| **`up_cap`** | 容量列 | 非负数字 `0 <= v <= 100000` | **上行（TCP 数据方向）**发包槽位数（单位：`1500 B packets`）；非空时覆盖同行 `cap`。 |
| **`down_cap`** | 容量列 | 非负数字 `0 <= v <= 100000` | **下行（TCP ACK 方向）**发包槽位数（单位：`1500 B packets`）；非空时覆盖同行 `cap`。 |
| **`delay`** | 可选 | `>= 0`（实数）或 **`-1`** | 上下行**通用**单向延迟（单位：`ms`）或丢包标记（`-1`）。当同行未填 `up_delay` / `down_delay` 时作为回落值。 |
| **`up_delay`** | 可选 | `>= 0`（实数）或 **`-1`** | **上行**单向延迟（`ms`）或丢包标记（`-1`）；非空时覆盖同行 `delay`。 |
| **`down_delay`** | 可选 | `>= 0`（实数）或 **`-1`** | **下行**单向延迟（`ms`）或丢包标记（`-1`）；非空时覆盖同行 `delay`。 |
| **`queue`** | 可选 | 非负整数 `0 <= q <= 1000000` | 上下行**通用**瓶颈缓冲区上限（单位：`1500 B packets`）。当同行未填 `up_queue` / `down_queue` 时作为回落值。 |
| **`up_queue`** | 可选 | 非负整数 `0 <= q <= 1000000` | **上行**瓶颈缓冲区上限（单位：`1500 B packets`）；非空时覆盖同行 `queue`。 |
| **`down_queue`** | 可选 | 非负整数 `0 <= q <= 1000000` | **下行**瓶颈缓冲区上限（单位：`1500 B packets`）；非空时覆盖同行 `queue`。 |
| **`comment`** | 可选 | 自由文本 | 行级注释或物理上下文标签（如 `5G_SA PCI=312 RSRP=-85dBm`、`end`），仿真器忽略。 |

---

## 四、同毫秒多行与跨毫秒槽位推进语义

对每个方向（`up` 与 `down` 独立维护状态机），记：
- `last_valid_delay`：最近一次显式给定的 `>= 0` 的单向延迟（若 `t = 0` 未提供则初始化为 `defaultDelayMs`，默认 `10.0` ms）；
- `last_queue`：最近一次显式给定的队列包数上限（若 `t = 0` 未提供则使用评测器传入的默认队列大小 `--queueBytes`）。

### 1. 单行槽位解析规则

当在时间戳 `t` 解析某方向的一行 `(cap_cell, delay_cell, queue_cell)` 时：
1. **队列状态更新**：
   - 若 `queue_cell` 非空：更新当前时刻该方向的队列上限 `last_queue = queue_cell`（字节上限为 `last_queue * 1500`）。在仿真到时刻 `t` 时，若队列中存量排队字节超过新上限，立即从队尾丢弃多余数据包（当 `last_queue == 0` 时即清空整个队列）。
   - 若 `queue_cell` 为空：保持 `last_queue` 不变。
2. **延迟与丢包属性解析**：
   - 若 `delay_cell` 为空：本行槽位为**正常投递槽位（`drop = false`）**，其延迟取 `slot_delay = last_valid_delay`；
   - 若 `delay_cell == -1`：本行槽位为**丢包槽位（`drop = true`）**，其传播延迟不适用，且**不修改 `last_valid_delay`**；
   - 若 `delay_cell >= 0`：本行槽位为**正常投递槽位（`drop = false`）**，其延迟取 `slot_delay = delay_cell`，同时**更新 `last_valid_delay = delay_cell`**。
3. **发包槽位注入**：
   - **同一毫秒的第一行（`t > prev_t` 或首行 `t == 0`）**：
     - 若 `cap_cell` 非空：以该批次 `(count = cap_cell, delay = slot_delay, drop)` 开启时间戳 `t` 的槽位列表；
     - 若 `cap_cell` 为空（例如该行仅修改了另一方向或仅修改了 `delay`/`queue`）：沿用上一毫秒的稳态槽位速率，并应用当前最新的 `last_valid_delay`。
   - **同一毫秒的追加行（`t == prev_t`）**：
     - 若 `cap_cell` 非空且 `cap_cell > 0`：向时间戳 `t` 的槽位列表末尾**追加**批次 `(count = cap_cell, delay = slot_delay, drop)`；
     - 若 `cap_cell` 为空或 `0`：该方向在本追加行不增加新槽位。

### 2. 跨毫秒区间 `[t_k, t_{k+1})` 的回放规则

当时间戳从 $t_k$ 跳到 $t_{k+1} > t_k$ 时：
- **在第 $t_k$ 毫秒当刻（$\tau = t_k$）**：
  - 门控严格按顺序执行 $t_k$ 收集到的所有槽位批次 $[(c_1, d_1, \text{drop}_1), (c_2, d_2, \text{drop}_2), \dots]$（包括 `drop = true` 的一次性精确丢包槽位）。
- **在后续过渡毫秒（$\tau \in [t_k + 1, t_{k+1})$，当 $t_{k+1} > t_k + 1$ 时）**：
  - 正常投递批次（`drop = false`）作为该区间的持续稳态每毫秒发包率继续在每个毫秒发放；
  - `delay = -1`（`drop = true`）的丢包批次：
    - 若 $t_k$ 同毫秒内既有正常包又有 `-1` 丢包行（或 `-1` 行的 `cap > 0`），则 `-1` 批次**仅在第 $t_k$ 毫秒当刻精确丢弃指定数量的数据包**，不会在后续 $t_k + 1 \dots t_{k+1}-1$ 每一毫秒重复误丢包；
    - 若在 $t_k$ 处想表达整段持续断流直到 $t_{k+1}$，直接写 `cap = 0`（如硬断网写 `cap = 0, delay = -1, queue = 0`）。

### 3. 门控逐包消费与延迟投递（ns-3 `LinesV2Gate`）

1. **先入队，后按槽位出队投递**：
   - 数据包到达瓶颈门控时，立即进入容量上限为 `current_queue_pkts * 1500` 字节的 FIFO 缓冲区（若 `queued_bytes + pkt_size > limit_bytes`，触发尾丢弃并计入 `dropped_pkts`）。
2. **每毫秒槽位批次顺序消费**：
   - 在每个毫秒 `tick`，门控遍历当前毫秒的槽位批次列表：
   - 对正常批次 `(count, delay_ms, drop=false)`：发放 `1500.0 * count + fractional_bytes` 字节额度，从队头依次弹出数据包消费额度；数据包完整出队时，记录其在瓶颈队列中的真实排队延迟 `qdelay = now - enq_time`，并经过该批次专属的 `delay_ms` 单向传播延迟（采用因果保序 `arrival = max(last_arrival, now + delay_ms)`）投递至接收端设备。
   - 对丢包批次 `(count, drop=true)`：发放 `1500.0 * count` 字节丢包额度，若此时瓶颈队列非空，从队头弹出对应的数据包并**直接丢弃**（计入信道丢包 `dropped_pkts`）；若此时瓶颈队列为空，该丢包槽位随当前毫秒结束自动作废。

---

## 五、完整示例

### 示例 1：同毫秒多批次不同延迟与精确丢包
```csv
time,cap,delay,queue,comment
0,2,20,400,init: 2 pkts/ms @ 20ms, queue=400 pkts
1,2,20,,1ms: first 2 pkts @ 20ms
1,1,30,,1ms: 3rd pkt @ 30ms (HARQ retx)
1,1,-1,,1ms: 4th pkt dropped (delay=-1)
2,3,,,2ms: 3 pkts/ms continuing last valid delay (30ms) & queue (400)
1000,0,,,end
```

### 示例 2：软切换 RLC 缓存（Hold）与硬断网清空队列（Drop）
```csv
time,up_cap,down_cap,up_delay,down_delay,up_queue,down_queue,comment
0,4,10,12,10,600,1000,5G steady: 48Mbps up / 120Mbps down
10000,0,,,,,,soft handover 80ms: up_cap=0 but up_queue stays 600 (Hold)
10080,20,,,,,,RLC burst release: 20 pkts in 1ms
10081,4,,,,,,back to 4 pkts/ms
30000,0,0,-1,-1,0,0,elevator hard outage: cap=0 and queue=0 flushes all buffered packets
32000,2,6,22,16,300,600,reconnect on 4G LTE: 24Mbps up, 22ms delay, 300 pkts queue
60000,0,0,,,,,end
```
