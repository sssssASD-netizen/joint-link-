# joint-link 通信协议与安全状态机规范（v1.0）

本文档定义上位机（Linux / 树莓派）与下位机（STM32 单关节节点）之间的串口通信契约、控制模式、安全状态机与故障码。上位机与下位机共用 `protocol/proto.h` 与 `protocol/proto.c`。

---

## 1. 物理层与串口参数

| 参数 | 配置 |
| :--- | :--- |
| 接口 | UART（USB-TTL / CH340） |
| 波特率 | `115200 bps` |
| 数据格式 | `8N1`（8 数据位、无校验、1 停止位） |
| 流控 | 无硬件流控、无软件流控 |
| 模式 | 原始字节流（Raw Mode） |

---

## 2. 下行帧格式（主机 → STM32）

```text
+------+------+------+------+------+------+-------------+------+------+
| SOF0 | SOF1 | VER  | TYPE | SEQ  | LEN  |   PAYLOAD   | CRCH | CRCL |
| 0xAA | 0x55 | 0x01 |  1B  |  1B  |  1B  |   0..16 B   |  1B  |  1B  |
+------+------+------+------+------+------+-------------+------+------+
               |<----------- CRC16-CCITT 覆盖范围 ------------>|
```

* **帧头**：固定 `0xAA 0x55`。
* **协议版本 `VER`**：固定 `0x01`。
* **帧序号 `SEQ`**：`uint8_t`，`0..255` 循环递增，所有下行帧共用同一序号序列；下位机检测跳号并累计 `skips`。
* **载荷长度 `LEN`**：`0..16` 字节，超限直接丢弃并重置解析状态机。
* **字节序约定**：
  * `PAYLOAD` 内多字节整数统一使用 **小端（Little-Endian）**。
  * `CRC16` 沿用 **大端（Big-Endian，高字节在前）**。
* **校验算法**：`CRC16-CCITT`（多项式 `0x1021`，初值 `0xFFFF`，无反射，无异或输出），覆盖 `VER`、`TYPE`、`SEQ`、`LEN` 及全部 `PAYLOAD`（共 `4 + LEN` 字节）。

---

## 3. 下行命令集

| `TYPE` | 名称 | `LEN` | `PAYLOAD` 结构（小端） | 行为与约束 |
| :---: | :--- | :---: | :--- | :--- |
| `0x01` | `HEARTBEAT` | `0` | 无 | 心跳喂狗（主机周期 `100 ms`，MCU 超时 `1000 ms` 未收到则触发 `HEARTBEAT_TIMEOUT` 进入 `FAULT`） |
| `0x02` | `SET_ENABLE` | `1` | `uint8_t enable` (`0`=失能, `1`=使能) | **不喂狗**；`enable=0` 从 `RUN` 回到 `SAFE`；`enable=1` 仅在 `SAFE` 且无活动故障时允许进入 `RUN`，在 `FAULT` 状态下必须拒绝 |
| `0x03` | `SET_TARGET` | `5` | `uint8_t mode` + `int32_t target` | 设置控制模式与目标值（详见第 4 节）；**不喂狗** |
| `0x04` | `CLEAR_FAULT` | `0` | 无 | 显式清除锁存故障；仅当当前无活动故障条件时，从 `FAULT` 回到 **`SAFE`**（绝不直接跳回 `RUN`） |

---

## 4. 控制模式与物理单位（`SET_TARGET`）

| `mode` | 名称 | `target` 含义与单位 | 有效范围 |
| :---: | :--- | :--- | :--- |
| `0` | `OPEN_LOOP` | 有符号 PWM 占空比（正转/反转） | `-999 .. +999` |
| `1` | `POSITION` | 目标关节角度，单位 **`0.01°`（cdeg）** | 受单关节软件限位约束（如 `-9000 .. +9000`） |
| `2` | `VELOCITY` | 目标关节角速度，单位 **`0.01°/s`**（预留） | 按台架额定转速限幅 |

> 使用 `int32_t` 定点数而非 `float`，适配无 FPU 的 STM32F103，避免浮点精度漂移与 `NaN` 风险。

---

## 5. 安全状态机

```mermaid
stateDiagram-v2
    [*] --> INIT
    INIT --> SAFE: 外设自检完成
    SAFE --> RUN: SET_ENABLE(1) 且无活动故障
    RUN --> SAFE: SET_ENABLE(0)
    RUN --> FAULT: 任意故障 / 急停 / 心跳超时
    SAFE --> FAULT: 硬件故障 / 急停 / 心跳超时
    FAULT --> SAFE: CLEAR_FAULT 且故障条件已解除
```

| 状态值 | 名称 | 电机输出 | 允许的操作 |
| :---: | :--- | :--- | :--- |
| `0` | `INIT` | 关闭（PWM=0, STBY=0） | 上电初始化完成后自动切至 `SAFE` |
| `1` | `SAFE` | 关闭（PWM=0, STBY=0） | 接收心跳、修改目标值、响应 `SET_ENABLE(1)` |
| `2` | `RUN` | 按 `mode` 与 `target` 周期输出（10 ms） | 实时控制、响应 `SET_ENABLE(0)` 切回 `SAFE` |
| `3` | `FAULT` | 强制关闭（PWM=0, STBY=0） | 锁存 `fault_mask`，拒绝 `SET_ENABLE(1)`，仅在条件解除后响应 `CLEAR_FAULT` 回 `SAFE` |

---

## 6. 故障码位图（`fault_mask: uint16_t`）

支持同时记录多个并发故障（按位或）：

| Bit | 掩码 | 名称 | 触发条件 |
| :---: | :--- | :--- | :--- |
| `0` | `0x0001` | `FAULT_HEARTBEAT_TIMEOUT` | 距上次有效 `HEARTBEAT` 超过 `1000 ms` |
| `1` | `0x0002` | `FAULT_ESTOP_KEY` | 板载物理急停按键触发 |
| `2` | `0x0004` | `FAULT_SOFT_LIMIT` | 关节实际角度超出软件限位 |
| `3` | `0x0008` | `FAULT_STALL_OR_ENCODER` | 电机堵转或编码器反馈异常 |
| `4` | `0x0010` | `FAULT_CMD_INVALID` | 下发模式或目标值超出安全允许范围 |

---

## 7. 上行状态上报（STM32 → 主机）

* **周期**：`100 ms`（`10 Hz`）；主机状态超时阈值默认 `500 ms`（5 倍上报周期）。
* **v1.0 文本帧格式**（以 `\r\n` 结尾，预留 `TYPE=0x81` 给未来高频二进制遥测）：

```text
t=<tick> st=<INIT|SAFE|RUN|FAULT> m=<mode> tgt=<target> pos=<pos_cdeg> vel=<vel_cdeg_s> d=<duty> f=<fault_hex> s=<skips>\r\n
```

示例：
```text
t=120 st=RUN m=1 tgt=4500 pos=4480 vel=12 d=180 f=0x0000 s=0
```

| 字段 | 类型 | 含义 |
| :--- | :--- | :--- |
| `t` | `uint32_t` | 下位机上报递增计数 |
| `st` | 枚举字符串 | `INIT` / `SAFE` / `RUN` / `FAULT` |
| `m` | `uint8_t` | 当前控制模式（`0`=开环, `1`=位置, `2`=速度） |
| `tgt` | `int32_t` | 当前生效目标值（单位随 `m` 而定） |
| `pos` | `int32_t` | 当前位置反馈（`0.01°`） |
| `vel` | `int32_t` | 当前速度反馈（`0.01°/s`） |
| `d` | `int16_t` | 当前实际有符号 PWM 占空比（`-999..+999`） |
| `f` | `0xXXXX` | 16 位十六进制 `fault_mask` |
| `s` | `uint32_t` | 接收序号跳号累计计数 |
