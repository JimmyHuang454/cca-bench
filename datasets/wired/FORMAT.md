# `datasets/wired/` 全双工有线逐槽位轨迹规范 (Full-Duplex Wired Slot Trace Format)

`datasets/wired/` 存放**纯数字全双工有线逐槽位（Slot-Level）链路轨迹**，既可以单独用于 `tcp-trace-bench --profile=wired` 评测有线链路，也可以作为**第二跳全双工有线回程 (`--wiredTrace`)** 任意接入到 `datasets/wireless/` 无线移动轨迹之后，组成两跳混合拓扑仿真。

## 核心规则

1. **纯数字、零单位后缀**：所有数值列严禁携带 `ms`、`s`、`mbps`、`kb`、`%` 等单位后缀。
2. **统一以 `1500 Bytes` 标准包数 (`packets`) 为容量与队列量纲**：
   - `cap / up_cap / down_cap`：每毫秒发放的 1500B 数据包槽位数（`1` 包/ms = `12 Mbps`）；
   - `queue / up_queue / down_queue`：瓶颈缓冲区可容纳的 1500B 数据包个数（`400` 包 = `600 KB`）。
3. **支持同毫秒多行 (`t_i >= t_{i-1}`) 逐批次控制**：同一毫秒可连续写多行（如 `1,2,20`、`1,1,30`、`1,1,-1`），按顺序注入不同延迟或丢包槽位。
4. **`delay = -1` 表达物理丢包槽位，留空 `""` 自动延续上一有效值**：`-1` 丢包行不覆盖记住的 `last_valid_delay >= 0`。

## 标准列定义

| 列名 | 必填/可选 | 纯数字物理量纲 |
| :--- | :--- | :--- |
| `time` | 必填 | 非负整数毫秒 (`ms`)，首行 `0`，非递减 `t_i >= t_{i-1}`，末行 `end_ms` |
| `cap` / `up_cap` / `down_cap` | 必填 | 每毫秒 1500B 数据包槽位数 (`packets`) |
| `delay` / `up_delay` / `down_delay` | 可选 | 单向传播延迟 (`ms`，`>= 0`) 或 `-1`（精确丢包槽位）；留空延续上一有效延迟 |
| `queue` / `up_queue` / `down_queue` | 可选 | 瓶颈缓冲区上限 (`1500B packets`)；`0` 清空队列；留空延续上一队列大小 |
| `comment` | 可选 | 自由文本注释 |
