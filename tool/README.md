# 解耦两跳网络采集与 ns-3 联合仿真系统 (`datasets/wireless/` $\times$ `datasets/wired/`)

本目录 (`tool/`) 提供一套跨平台（**Android / Windows / macOS / Linux**）的实地网络轨迹采集与自动合成落盘工具链，采用 **「无线移动轨迹」与「全双工有线链路」彻底解耦** 的架构：

- **第一部分：`datasets/wireless/`（纯无线空口移动轨迹）**
  - 拿着手机进出房间、在多人共用 Wi-Fi 咖啡馆/会议室、或在高铁/高速/地铁中零流量采集真实无线电状态（`SSID / BSSID / 频段 / RSSI / RSRP / RSRQ / SINR / 物理协商速率 / 多人空口忙占率 busy_load / AP 独立队列 / 软硬漫游切换`）。
- **第二部分：`datasets/wired/`（纯全双工有线逐槽位轨迹）**
  - 用 PC/Mac 网线或手机 Type-C 转 RJ45 有线网卡全双工实测路由器 WAN 口到公网 Server 的逐毫秒发包槽位（`1500B packets`）、同毫秒多批次延迟、`-1` 精确丢包槽位与动态队列深度。
- **ns-3 两跳自由组合仿真 ($M \times N$)**：
  - 采一次无线移动轨迹，可在 ns-3 中任意接入不同有线网线轨迹（家庭 100M 光猫、校园网晚高峰、跨国 150ms 高延迟有线回程等）进行物理级联合仿真！

---

## 一、快速上手 (Quick Start)

### 1. 启动自建鉴权 Server (`trace-server`)
```bash
cd tool
make build-rust
make run-server LISTEN=0.0.0.0:9527 PASSWORD=copa-trace-secret
```
服务端会自动根据客户端所选模式，将采集合成的结果落盘到：
- 无线移动轨迹：`datasets/wireless/<数据集>/<场景名>.csv`
- 全双工有线轨迹：`datasets/wired/<数据集>/<场景名>.csv`

### 2. 启动跨平台客户端 (`Flutter App` 或 `trace-client` CLI)
- **macOS 桌面端一键运行**：`cd tool && make run-macos`
- **Android 真机调试**：`cd tool && make build-android-rust && cd flutter_app && flutter run`
- **Android 发布版 APK**：`cd tool && make build-android-apk`
- **命令行 CLI 快速采集**：
  ```bash
  # 采集无线移动轨迹 -> datasets/wireless/field_wifi/room_walk.csv
  ./rust_core/target/release/trace-client \
    --server 127.0.0.1:9527 --password copa-trace-secret \
    --dataset field_wifi --scenario room_walk --duration-ms 15000 --wireless

  # 采集全双工有线轨迹 -> datasets/wired/field_wired/home_fiber.csv
  ./rust_core/target/release/trace-client \
    --server 127.0.0.1:9527 --password copa-trace-secret \
    --dataset field_wired --scenario home_fiber --duration-ms 30000 --wired
  ```

### 3. 在 ns-3 中自由组合重放
```bash
# 1) 两跳联合仿真：第一跳 802.11ax 半双工无线移动 + 第二跳全双工有线逐槽位回程
./ns3/ns-3/build/scratch/ns3-dev-tcp-wifi-bench-optimized \
  --wirelessTrace=datasets/wireless/sample/wifi_room_to_4g_walk.csv \
  --wiredTrace=datasets/wired/sample/home_100m_fiber.csv \
  --cc=copa_auto_nc

# 2) 仅跑无线移动轨迹（第二跳使用默认理想 10Gbps + serverDelayMs 有线）
./ns3/ns-3/build/scratch/ns3-dev-tcp-wifi-bench-optimized \
  --wirelessTrace=datasets/wireless/sample/wifi_room_to_4g_walk.csv \
  --serverDelayMs=10 --cc=copa_auto_nc

# 3) 单独跑全双工有线逐槽位评测（支持 run_trace_bench.py 批量矩阵评测）
./ns3/ns-3/build/scratch/tcp-trace-bench/ns3-dev-tcp-trace-bench-optimized \
  --profile=wired \
  --lineFile=datasets/wired/sample/home_100m_fiber.csv \
  --stopTime=5 --ccs=copa_auto_v3_nc --evalJson=1
```

---

## 二、解耦两跳架构图

```mermaid
flowchart LR
    subgraph Hop1["第一部分：无线空口移动轨迹 (datasets/wireless/)"]
        W_COL["手机零流量采集<br/>• SSID / BSSID / 频段 / RSSI / PHY速率<br/>• 4G/5G PCI / RSRP / RSRQ / SINR<br/>• 多人忙占率 busy_load & AP独立队列"]
        W_CSV[("datasets/wireless/*.csv")]
        W_COL --> W_CSV
    end

    subgraph Hop2["第二部分：全双工有线链路轨迹 (datasets/wired/)"]
        L_COL["PC / Type-C网口全双工脉冲饱和采集<br/>• 逐毫秒 up_cap / down_cap (1500B包)<br/>• 同毫秒多批次 delay & -1丢包槽位<br/>• 动态光猫/路由器队列 up_queue/down_queue"]
        L_CSV[("datasets/wired/*.csv")]
        L_COL --> L_CSV
    end

    subgraph NS3["ns-3 两跳组合引擎 (tcp-wifi-bench)"]
        STA["Node 0: 手机 STA"] <-->|"Hop 1: 原生 802.11ax 半双工 MAC/PHY<br/>+ 背景争用 STA + 动态 AP 队列<br/>(--wirelessTrace)"| AP["Node 1: 路由器 AP"]
        AP <-->|"Hop 2: 全双工有线逐槽位门控<br/>(MahimahiGate)<br/>(--wiredTrace)"| SRV["Node 2: 公网 Server"]
    end

    W_CSV --> STA
    L_CSV --> SRV
```

---

## 三、两类轨迹格式规范

- **第一跳纯无线移动轨迹规范**：参见 [datasets/wireless/FORMAT.md](file:///Users/qwe/Desktop/my/project/copa-delta-repro/datasets/wireless/FORMAT.md)
  - 14 列：`time,tech,ssid,ap_id,freq_mhz,rssi_dbm,rsrq_db,sinr_db,tx_phy_mbps,rx_phy_mbps,busy_load,ap_queue_pkts,event,comment`
  - 示例文件：[datasets/wireless/sample/wifi_room_to_4g_walk.csv](file:///Users/qwe/Desktop/my/project/copa-delta-repro/datasets/wireless/sample/wifi_room_to_4g_walk.csv)
- **第二跳全双工有线逐槽位轨迹规范**：参见 [datasets/wired/FORMAT.md](file:///Users/qwe/Desktop/my/project/copa-delta-repro/datasets/wired/FORMAT.md)
  - 纯数字 8 列：`time,up_cap,down_cap,up_delay,down_delay,up_queue,down_queue,comment`
  - 示例文件：[datasets/wired/sample/home_100m_fiber.csv](file:///Users/qwe/Desktop/my/project/copa-delta-repro/datasets/wired/sample/home_100m_fiber.csv)、[slot_delay_and_drop.csv](file:///Users/qwe/Desktop/my/project/copa-delta-repro/datasets/wired/sample/slot_delay_and_drop.csv)、[handover_hold_vs_drop.csv](file:///Users/qwe/Desktop/my/project/copa-delta-repro/datasets/wired/sample/handover_hold_vs_drop.csv)

---

## 四、核心设计亮点

1. **彻底消除半双工自干扰与「拥塞算法未打满」失真**：
   - 无线跳不再通过双向满速打流测死锁带宽，而是由 **ns-3 原生 `802.11ax` 半双工 MAC/PHY** 根据拥塞控制算法当时的真实发包行为动态计算 CSMA/CA 争用、A-MPDU 聚合与退避；算法没打满时，空口自然宽裕。
2. **多 AP / 多频段差异化队列与漫游交接**：
   - `datasets/wireless/` 记录每个接入点（如 5GHz 主路由 `600` 包队列 vs. 2.4GHz 扩展器 `160` 包浅队列 vs. 4G 基站 `900` 包 RLC 队列）的 `ap_queue_pkts` 与切换事件（`ROAM_HOLD_35MS` / `SOFT_HO_HOLD_50MS` / `HARD_HO_FLUSH`），ns-3 在漫游瞬间实时缩放或清空 `FifoQueueDisc`。
3. **Rust 原生双线程探测引擎（零外部依赖）**：
   - 独立阻塞收包线程 + 独立纳秒级自旋对齐发包线程，规避异步定时器 1ms Tick 抖动，稳定跑满高吞吐有线全双工链路。
4. **Flutter 3-Tab 跨平台工作台**：
   - **Tab 0 `实时遥测`**：4 维 KPI + 实时波形 + 一键物理事件打标；
   - **Tab 1 `合成预览与日志`**：自动识别 `datasets/wireless` 与 `datasets/wired` 两种 CSV，渲染 6 维体检卡、时间轴总览图与彩色语义徽章明细表；
   - **Tab 2 `设置`**：统一管理 Server 地址/密码、语言/主题（默认跟随系统并自动记忆）、网卡绑定、场景预设与 `wireless / wired` 采集模式切换。

---

## 五、常用 Make 命令（在 `tool/` 目录下执行）

| 命令 | 说明 |
| :--- | :--- |
| `make build` | 编译 Rust Release 版 `trace-server`、`trace-client` 与 `libtrace_core` 动态库 |
| `make test` | 运行 Rust 核心单元测试（5 项）与 Python/ns-3 `wired` 回归测试（6 项） |
| `make run-server` | 启动带密码鉴权的 `trace-server`（自动落盘到 `datasets/wireless/` 与 `datasets/wired/`） |
| `make build-android-rust` | 交叉编译 Android `arm64-v8a` 版 `libtrace_core.so` 到 `jniLibs/` |
| `make build-android-apk` | 构建 Android Release APK |
| `make run-macos` | 编译 Rust 核心并直接启动 macOS 桌面版 Flutter GUI |
