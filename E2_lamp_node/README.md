# E2_lamp_node · 路灯执行节点（E53_SC1）

> 四块板里的 **#2 执行节点**：把现场光照报给主控，执行主控下发的开关灯命令；  
> 主控失联 60 秒后自己按光照决策 —— **断网也能联动**的执行侧实现。

---

## 一、角色与端口

| 项   | 值                                                        |
| --- | -------------------------------------------------------- |
| 上报  | 发往主控 `GATEWAY_PORT = 8888`                               |
| 收命令 | 本机监听 `LOCAL_PORT = 8890`                                 |
| 发现  | 广播 `WHO=GW` 到 `255.255.255.255:8888`，网关回 `GWA=<ip>,8888` |

## 二、报文

上报（**每 1 秒一次**，FR-03 硬指标；灯态变化时立即补一条）：

```
NODE=LAMP,L=156,LED=0
```

心跳（每 10 秒一条，多一个 `HB=1` 字段，主控按 `L=` 解析不用改）：

```
NODE=LAMP,L=156,LED=0,HB=1
```

命令（主控 → 本节点 8890）：

| 命令                 | 含义                  |
| ------------------ | ------------------- |
| `CMD=LIGHT,LED=1`  | 开灯，并进入 MANUAL（主控优先） |
| `CMD=LIGHT,LED=0`  | 关灯，并进入 MANUAL       |
| `CMD=LIGHT,AUTO=1` | 交回 AUTO，本地按光照自行决策   |
| `CMD=PING=1`       | 要求立即回报一次当前状态        |

## 三、AUTO / MANUAL 双模（本节点的核心逻辑）

```
上电 ──> 灯先点亮（fail-safe：宁可多亮，不能黑着）+ AUTO
          │
          ├─ AUTO：光照 < 20 lux 开灯，> 40 lux 关灯，20~40 之间保持不变（迟滞）
          │
          ├─ 收到 CMD=LIGHT,LED=x ──> MANUAL，完全听主控
          │
          └─ MANUAL 下 60 秒没有收到任何命令 ──> 自动回 AUTO
                        ↑ 主控死机 / 拔网线 / 换热点，路灯自己继续工作
```

**为什么必须有迟滞**：E53_SC1 的灯只有 `ON/OFF` 两态，没有 PWM 调光。  
门限只设一个值时，光照恰好在门限附近抖动会让灯疯狂闪烁；留出 20~40 的缓冲区就不会。

**为什么读数为 0 不处理**：BH1750 偶尔会读回 0，若当成"全黑"会误开满灯。  
本节点把 0 视为本次读取失败，保持上一次有效值。

## 四、编译与烧录

本目录是工程里的一个子目录，单独编不了，必须放进工程：

```
applications/BearPi/BearPi-HM_Nano/sample/emergency-station/E2_lamp_node/
```

一次只能启用一个 app，编辑 `sample/BUILD.gn`：

```gn
features = [
    "emergency-station/E2_lamp_node:lamp_node",   # 烧路灯时开这个
]
```

然后：

```bash
cd ~/project/bearpi-hm_nano
python build.py BearPi-HM_Nano
```

烧录：HiBurn 选 `out/BearPi-HM_Nano/Hi3861_wifiiot_app_allinone.bin`，串口 921600，烧完按复位。

## 五、现场要改的地方（只有两个宏）

`lamp_node.c` 开头：

```c
#define WIFI_SSID       "ZTE_93F8F4"     /* 和主控连同一个 2.4G 热点 */
#define WIFI_PASSWORD   "5D554327H3"
#define GATEWAY_IP      "192.168.0.74"   /* 连不上会自动广播 WHO=GW 发现 */
```

> **Hi3861 只支持 2.4GHz**。SSID 带 `_5G` 后缀的那个频段连不上，这是硬件限制。

## 六、验收标准

1. 串口出现 `[DISC] 找到网关 192.168.x.x`（或 `发现失败，用硬编码地址`）
2. 主控串口能看到 `NODE=LAMP` 上报，网页看板的光照字段在变
3. 主控点"开灯/关灯"，板子上的灯跟着变，串口打印 `[CMD] ... => CMD=LIGHT,LED=1`
4. **拔掉主控（或换个热点不重烧），路灯仍在 20 lux 以下自动开灯** —— 断网自治  
   |  |  |  |  
   | --- | --- | --- |
5. 串口每秒一行 `[LOCAL] L=... LED=... MODE=AUTO|MANUAL NET=UP|DOWN`

##
