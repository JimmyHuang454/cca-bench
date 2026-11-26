# `datasets/wireless/` 纯无线移动轨迹规范 (Wireless Mobility Trace Format)

`datasets/wireless/` 存放**第一跳纯无线接入移动轨迹**（Wi-Fi 5G/2.4G、4G LTE、5G NR），完全独立于第二跳全双工有线公网回程。

在 ns-3 仿真中，任意一份 `datasets/wireless/*.csv` 都可以与任意一份 `datasets/wired/*.csv` 自由组合（$M \times N$ 两跳联合仿真）：
```bash
./ns3/ns-3/build/scratch/ns3-dev-tcp-wifi-bench-optimized \
  --wirelessTrace=datasets/wireless/sample/wifi_room_to_4g_walk.csv \
  --wiredTrace=datasets/wired/sample/home_100m_fiber.csv \
  --cc=copa_auto_nc
```

## 标准 CSV 列定义（14 列）

| 列名 | 类型 | 物理含义 |
| :--- | :--- | :--- |
| `time` | 整数 (`ms`) | 毫秒时间戳，首行必须为 `0`，末行 `event=END` 标定结束时刻 |
| `tech` | 字符串 | 接入制式：`WIFI`、`LTE`、`NR` |
| `ssid` | 字符串 | Wi-Fi SSID 名称（蜂窝网填 `CELL`），用于区分同 SSID 漫游与跨 SSID 硬切换 |
| `ap_id` | 字符串 | 接入点唯一标识：Wi-Fi `BSSID` 或蜂窝基站 `PCI_xxx` |
| `freq_mhz` | 整数 (`MHz`) | 载波频率（如 `5180` = 5GHz Wi-Fi，`2412` = 2.4GHz Wi-Fi，`1800`/`3500` = 4G/5G） |
| `rssi_dbm` | 整数 (`dBm`) | 接收信号强度（Wi-Fi RSSI / 4G-5G RSRP），直接驱动 ns-3 无线衰减与 MCS 速率自适应 |
| `rsrq_db` | 整数 (`dB`) | 参考信号接收质量（用于识别基站多用户 PRB 负载） |
| `sinr_db` | 整数 (`dB`) | 信噪比 |
| `tx_phy_mbps` | 整数 (`Mbps`) | 终端测得的上行空口物理层协商速率 |
| `rx_phy_mbps` | 整数 (`Mbps`) | 终端测得的下行空口物理层协商速率 |
| `busy_load` | 浮点数 (`0.0..0.95`) | 多人共享同一 Wi-Fi / 基站时的背景空口忙占率，在 ns-3 中直接驱动同 AP 背景竞争 STA 节点 |
| `ap_queue_pkts` | 整数 (`packets`) | 当前 AP / 频段 / 基站的独立缓冲区包数上限（1500B/包），切换 AP 时动态缩放 ns-3 队列 |
| `event` | 字符串 | 切换事件标识：`ROAM_HOLD_<ms>MS`（同网漫游暂存）、`SOFT_HO_HOLD_<ms>MS`（基站软切换 RLC 缓存）、`HARD_HO_FLUSH`（跨网硬切换清空旧 AP 队列）、`END` |
| `comment` | 字符串 | 自由文本注释 |
