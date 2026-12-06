# Clockplate 串口协议 v0.2

棒子（M5StickS3）与上位机之间走 USB CDC（`/dev/ttyACM0`），NDJSON：一行一条 JSON，`\n` 结尾。
单行上限 512 字节。波特率名义 115200（CDC 下无实际意义）。

**打开端口时保持 DTR/RTS 为低**，否则板子会复位。pyserial：先构造 `Serial()`，设
`dtr=False; rts=False` 再 `open()`。注意内核 open tty 时仍会先拉高 RTS，pyserial 再拉低
产生复位沿——**任何一次 open 都会 RST 板子**，所以串口必须长连接。

上位机实现（`clockctl.py`）因此采用 daemon 架构：

- `clockctl serve`：daemon 独占串口（只 open 一次），监听 unix socket
  `/tmp/clockctl-<tty名>.sock`，日志在 `/tmp/clockctl-<tty名>.log`
- 其余子命令自动 spawn daemon（若未运行）并经 socket 转发；daemon 串行化命令、
  把回执路由回请求方、把事件广播给所有 `watch` 客户端
- socket 上的报文与串口同格式（NDJSON）；`{"cmd":"watch"}` 为订阅事件，
  回 `{"ok":true,"watching":true}` 后持续推送事件直到断开

调试日志行以 `[` 开头（`[wifi] ...`、`[card] ...`），上位机应忽略非 JSON 行。

## 上位机 → 棒子

| cmd | 参数 | 说明 |
|---|---|---|
| `insert` | `card:{id,type,title,done,createdAt,end}` | 插卡/更新卡。同 id 重复 insert 更新字段但保留工时与会话 |
| `remove` | `id` | 拔卡 |
| `clear` | — | 清空挂架 |
| `ping` | — | 探活，回 `cards` 数量 |
| `list` | — | 查询挂架全部卡片及工时明细 |

card 字段：

- `id` string，必填，≤31 字节
- `type` string，默认 `punch`。已实现渲染：`punch`（Nightcord 式任务票）、`countdown`（倒计时）；其余类型按 countdown 缺省页渲染（通用 fallback 待做）
- `title` string，UTF-8，≤95 字节，屏幕按宽度截断
- `done` bool，默认 false
- `createdAt` epoch 秒，默认设备当前时间
- `end` epoch 秒，countdown 的目标时刻；0/缺省 = 未设置

挂架容量 8 张；每卡工时明细保留最近 8 条 session（更早的挤出）。
**NVS 持久化**：insert/remove/clear/punch 即存，开工中每 60s 存一次检查点；
断电丢失的进行中 session 在下次启动时按最后 checkpoint 收尾（无有效 checkpoint 则记 0s）。

示例：

```json
{"cmd":"insert","card":{"id":"001","type":"punch","title":"Qoder 创造营","createdAt":1796541489}}
{"cmd":"insert","card":{"id":"ai1","type":"countdown","title":"AI Reset","end":1796551089}}
{"cmd":"remove","id":"001"}
{"cmd":"clear"}
{"cmd":"ping"}
{"cmd":"list"}
```

## 棒子 → 上位机

回执（每条命令恰好一条）：

```json
{"ok":true,"id":"001"}
{"ok":true,"pong":true,"cards":2}
{"ok":true,"cards":[{...card..., "working":false,"workSecs":40,"sessions":[{"start":1796541489,"end":1796541529}]}]}
{"ok":false,"error":"rack full"}
```

错误字符串：`bad json` / `cmd required` / `card required` / `card.id required` /
`rack full` / `no such card` / `unknown cmd` / `line too long`。

事件（异步，无回执对应关系）：

```json
{"event":"hello","fw":"clockplate/0.2"}
{"event":"punch","id":"001","action":"start","at":1796541489,"workSecs":0}
```

- `hello`：每次上电/复位后一条
- `punch`：设备上按 A 键开工/收工。`action` = `start` | `stop`，`at` = 设备 epoch，
  `workSecs` = 含本次的累计工时。`stop` 时设备已把 session 收尾，`list` 可取明细

## 设备端交互（与协议无关，仅供上位机 UI 提示）

- 主屏：左 70% 时钟/IP/电池，右 30% CLIPS 列表；A 切换选中，B 打开
- 票页：A 打卡（start/stop），B 返回；倒计时页：B 返回