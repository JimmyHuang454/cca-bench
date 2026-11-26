# `datasets/bench-for-ccas` 数据集目录说明

本目录按**链路仿真模型**清晰划分为两大顶层分类：

1. **`full-duplex/` — 全双工 6 列 `Lines` 轨迹数据集（13 组 / 219 场景）**
   - 格式：6 列 `time_ms,dir,speed,delay_ms,queue_capability,comment`（`*.fd.csv` 或 `.csv`），由 ns-3 `LinesLinkGate` 驱动，上下行独立排队与丢包。
   - 包含组别：`cellular-traces-2018`、`cellular-traces-nyc`、`leocc`、`lumos`、`mahimahi`、`opennetlab-fcc-wired`、`opennetlab-mmwave-5g`、`opennetlab-norway-3g`、`pantheon`、`scenario-multihop`、`scenario-wired`、`scenario-wireless`、`synthetic`。

2. **`wireless-hd/` — 半双工无线模拟（`*.hd.csv`）与异构混合多跳数据集（3 组 / 6 场景）**
   - 格式：17 列 `*.hd.csv`（Wi-Fi 4/5/6/7 或 LTE/NR 物理/竞争状态轨迹），在 ns-3 中支持 `--wireless-engine fast`（共享空口守恒 / 蜂窝 PF+TDD）与 `--wireless-engine phy`（原生 802.11ax MAC/PHY）。
   - 包含组别：
     - `wifi-hd/`：纯无线 Wi-Fi 单跳轨迹
     - `cellular-hd/`：5G TDD / 4G FDD 单跳轨迹
     - `mixed-multihop/`：无线半双工 Hop 1 + 家用光纤全双工 `*.fd.csv` Hop 2 级联

## `run_bench.py` 常用选择方式

```bash
# 查看全双工与无线半双工全部分组
python3 ns3/ns3-overlay/scratch/bench-for-ccas/run_bench.py --list-datasets

# 按分类单跳运行
python3 ns3/ns3-overlay/scratch/bench-for-ccas/run_bench.py --datasets full-duplex/lumos
python3 ns3/ns3-overlay/scratch/bench-for-ccas/run_bench.py --datasets wireless-hd/wifi-hd --wireless-engine phy

# 直接用 `+` 串联无线 Hop 1 + 全双工 Hop 2（同样支持直接写进 run_bench.py 顶部 SELECTED_DATASETS）
python3 ns3/ns3-overlay/scratch/bench-for-ccas/run_bench.py \
  --datasets "wireless-hd/wifi-hd + full-duplex/pantheon" --wireless-engine fast

# 按跳自由搭配：第 1 跳无线 × 第 2 跳全双工有线
python3 ns3/ns3-overlay/scratch/bench-for-ccas/run_bench.py \
  --hop 1=wireless-hd --hop 2=full-duplex/scenario-wired:home_*.csv --wireless-engine fast
```
