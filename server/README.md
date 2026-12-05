# 服务层与应用层（云端旁路）

这是 SRS 第 10 章（FR-24 ~ FR-31）对应的实现：网关把状态送到这里，这里入库、展示、并接受远程命令。

**它不是主链路。** 这个服务停掉，四块板之间的联动照常工作；只是网页上看不到数据和曲线。

## 一、它长什么样

```
emergency-station/server/
├── app.py                 # 一个文件：UDP 收报 + SQLite + REST + WebSocket + 命令转发
├── static/index.html      # 单页看板（原生 H5 + canvas，不依赖前端框架）
├── tools/sim_gateway.py   # 没有板子时用来灌数据的模拟器
├── requirements.txt
└── station.db             # 运行时自动生成
```

三条数据流：

| 方向 | 通道 | 端口 | 说明 |
|---|---|---|---|
| 网关 → 服务 | UDP，一行 JSON | 9000 | 每秒或每 5 秒一条 |
| 服务 → 网页 | WebSocket `/ws` | 8000 | 收到即推，刷新 ≤ 2 s |
| 网页 → 网关 | HTTP POST → UDP | 8000 → 网关 8889 | 命令经网关转发，不直达节点 |

## 二、跑起来（3 步）

```bash
cd ~/project/bearpi-hm_nano/applications/BearPi/BearPi-HM_nano/sample/emergency-station/server

# 1. 装依赖（只需一次）
python3 -m pip install -r requirements.txt

# 2. 启动（网关 IP 会从收到的报文里自动学习，不用手填）
python3 app.py --host 0.0.0.0 --port 8000

# 3. 浏览器打开
#    http://127.0.0.1:8000/
```

如果只想先在电脑上看到效果、暂时不管板子：

```bash
# 另开一个终端
python3 tools/sim_gateway.py --server 127.0.0.1 --port 9000
```

模拟器支持交互命令：`t 35`（把温度推到 35 ℃，触发告警）、`l 10`（暗到触发照明）、`box 1`（物资告警）、`stop`（停止上报，15 秒后节点变离线）。

## 三、接口一览

| 方法 | 路径 | 作用 |
|---|---|---|
| GET | `/` | 看板页面 |
| GET | `/healthz` | 存活探测（返回已存样本数、网关地址、在线连接数） |
| GET | `/api/latest` | 最新环境值 + 各节点在线状态 |
| GET | `/api/history?minutes=10&limit=300` | 曲线数据 |
| GET | `/api/alarms?limit=50` | 告警列表 |
| POST | `/api/cmd` | 下发命令，body `{"cmd":"LED=1"}`，需 `X-Token` 头 |
| POST | `/api/admin/purge` | 清空样本/告警/命令记录（演示前用），需 `X-Token` 头 |
| WS | `/ws` | 实时推送 |

令牌通过环境变量设置，默认 `changeme`：

```bash
STATION_TOKEN=your-secret python3 app.py
```

清库（演示前把模拟器留下的假数据洗掉）：

```bash
curl -X POST http://127.0.0.1:8000/api/admin/purge -H "X-Token: changeme"
# 返回 {"ok":true,"samples":1234,"alarms":9,"commands":0}
```

## 四、几个实现上的取舍

**1. 为什么服务端也开一个 UDP 端口，而不是只连云端。**
演示现场的网络不可控。UDP 直连服务端这条路不依赖任何云服务，笔记本开着就能用；MQTT 那条路等云端账号就绪后再接（见第五节），两条路都写同一个 `store_sample()`，互不冲突。

**2. 去重键是 `(node, ts)`。**
网关断网期间会缓存记录，恢复后按序补传（FR-29）。补传必然有重复，用数据库唯一约束挡住，比在代码里维护一个已处理列表更可靠。

**3. 告警有 60 秒冷却。**
温度超过阈值时每秒都会命中一次规则，如果每次都写一条告警，一分钟就是 60 行噪声。改成同类告警 60 秒内只记一次——这是"告警抑制"，也是现场最容易被忽略的一处体验问题。

**4. 命令要带令牌。**
`POST /api/cmd` 校验 `X-Token`，命令长度限制 64 字节且不允许换行。板子那边收到的是纯文本协议，一旦被注入换行就可能变成两条命令。这一层校验很薄，但比完全没有好。

## 五、云平台怎么接（下一步）

华为云 IoTDA 的接入已经验证过（属性上报 + 命令下发）。设备侧只需要把上报目标从"服务端 UDP 9000"换成"MQTT 主题"，或者两条都发。服务端这边加一个订阅者：

```python
# cloud/bridge.py（待写）
# 订阅 $oc/devices/{device_id}/sys/properties/report 对应的上行消息，
# 解析后调用与 UDP 相同的 store_sample()，其余逻辑完全复用。
```

这样"本地直连"与"云端旁路"共用一套入库与展示，不会出现两份数据。

## 六、MQTT 旁路（双链路）

板子同时走两条路把同一份 JSON 送上来，互不影响：

| 链路 | 路径 | 用途 | 板端开关 |
|---|---|---|---|
| UDP | 板子 → 后端 `:9000` | 兜底、现场直连、调试最快 | `SRV_LINK_UDP` |
| MQTT | 板子 → broker `:1883` → 后端订阅 | 云端旁路（本地 Mosquitto 或华为云） | `SRV_LINK_MQTT` |

两条都发时，数据库按 `(node, ts)` 去重只存一条；日志分别打 `[UDP] <-` 与 `[MQTT] <-` 标明来源。

**跑起来**

```bash
# 1) 确认 broker 在听（Windows）
netstat -ano | findstr :1883
# 2) 启动后端，UDP 与 MQTT 同时起，不需要额外参数
python3 app.py --host 0.0.0.0 --port 8000
# 3) 看到这两行说明通了
#    [MQTT] 已连接 192.168.43.234:1883，订阅 station/gw/state
#    [MQTT] <- station/gw/state {"node":"GW",...}
```

**只想跑 UDP**

```bash
MQTT_DISABLE=1 python3 app.py --host 0.0.0.0 --port 8000
```

**broker 地址不对**（换热点、换电脑）

```bash
MQTT_BROKER=192.168.43.234 python3 app.py --host 0.0.0.0 --port 8000
```

环境变量：`MQTT_BROKER`（默认 192.168.43.234）、`MQTT_PORT`（1883）、`MQTT_TOPIC_STATE`（`station/gw/state`）、`MQTT_TOPIC_CMD`（`station/gw/cmd`）、`MQTT_DISABLE`（置 1 关闭）。

**命令走哪条**：`/api/cmd` 先试 MQTT 发布，broker 未连接时自动回退到 UDP 网关端口 8889，响应里的 `detail` 会写明实际走了哪条。

## 七、当前状态

- [x] UDP 收报、去重入库、7 天保留策略
- [x] 看板：环境卡片、10 分钟曲线、节点在线表、告警列表、五个控制按钮
- [x] 命令下发 + 令牌校验 + 记录
- [x] 模拟器，可无板演示
- [ ] 设备侧 JSON 上报（`yizhan_node.c` 待加一个 5 秒上报任务）
- [ ] MQTT 桥接（本地 EMQX 或华为云 IoTDA）
- [ ] 离线缓存补传的设备侧实现（服务端去重已就绪）
