# tmallgenie-bridge

在局域网里**模拟一台虚拟天猫精灵**，让 Home Assistant 通过文本口令控制**天猫平台账号下的设备**。

---

## 三点说明（务必先读）

### 1. 基于上游项目开发，感谢原作者

本项目**基于 [sepnic/tmallgenie_open](https://github.com/sepnic/tmallgenie_open) 开发**，由衷感谢原作者 sepnic 开源了 Genie SDK 的适配层接口与核心源码。没有这个项目，就没有本桥接。上游采用 Apache-2.0 许可，其 README 声明「仅用于个人研究学习，不可商用」，请一并遵守。本仓库**不重新分发**上游任何源码，也不分发闭源的 `libtmallgenie_protocol.a`，构建时由 Dockerfile 自动拉取上游（见 `NOTICE`）。

### 2. 方向别搞反（重要的事情说三遍）

> **是用 HA 控制天猫平台的设备，不是用天猫精灵控制 HA 的设备。**
>
> **是用 HA 控制天猫平台的设备，不是用天猫精灵控制 HA 的设备。**
>
> **是用 HA 控制天猫平台的设备，不是用天猫精灵控制 HA 的设备。**

常见的「天猫精灵 + HA」方案是反向的：对音箱说话 → 天猫精灵云端 → HA 暴露的实体。本项目完全相反：HA 自动化 / 文本框 → 本容器里的虚拟精灵 → 阿里云端 → **同账号下已接入天猫精灵平台的真实设备**。HA 里不会新增任何天猫设备实体，也不会把 HA 设备暴露给天猫精灵。

### 3. 原理：局域网里的一台「假音箱」

容器跑的是上游 SDK 的**客户端**（一台虚拟智能音箱），不是设备控制 API。原理链路：

```
HA (text.genie_command / 自动化)
   │  POST /say {"text":"打开电热毯"}
   ▼
tmallgenie-bridge 容器（虚拟天猫精灵，无声卡 dummy 适配层）
   │  GenieSdk_Callback_t.onTextRecognize()  ← 把文本伪装成"语音识别结果"
   ▼  一条出站 WebSocket（g-aicloud.alibaba.com:443）
阿里云端 Genie 服务：账号鉴权 → NLU 理解口令 → IoT 下发控制
   ▼
同一天猫精灵账号下的真实设备（开关 / 温度 / 风速 / 童锁 …）
```

核心是 `onTextRecognize` 文本注入：SDK 原本靠麦克风 + ASR 得到文本，桥接直接把 HTTP 请求里的文本塞进同一入口，云端收到后按"这台音箱听到了什么"处理，NLU 命中智能家居域后由**云端**去控制设备。音箱必须先用天猫精灵 App **扫码绑定为会员**（访客模式没有 IoT 权限），云端才会把口令落到该账号的设备上。云端回复文本从 `AliGenie.Speaker - Speak` 的 `payload.text` 抓取，做成 HA 传感器。

---

## 能力边界

| | |
|---|---|
| ✅ 能做 | 注入自然语言口令 → 阿里 NLU → 云端下发控制（开关、温度、风速、童锁等） |
| ✅ 能做 | 收取云端最后一条**回复文本**（`sensor.genie_reply`），判断口令是否被理解 |
| ❌ 不能做 | 设备列表、状态回读、设备级定向 API、执行结果确认 |
| ⚠️ 前提 | 虚拟音箱必须绑定会员（扫码）；`data/` 必须持久化 |
| ⚠️ 口令 | 用天猫精灵 App「语音口令」列表里的**标准别名**（如「电热毯」），不是自定义显示名（如「石墨烯地暖垫」）；温度用中文数字如「三十」，或「调高一点 / 调低一点」 |

## 文件结构

```
tmallgenie-bridge/
├─ src/GenieBridge.c          HTTP 桥接 + SDK 生命周期 + 二维码 + 回复抓取
├─ src/GenieVendor_Dummy.c    无声卡适配层（pcm 丢弃/静音、账号与 MAC 持久化）
├─ include/GenieVendor.h      适配层头文件（复制自上游接口定义）
├─ CMakeLists.txt             构建（链接上游 src + 预编译协议库，无 ALSA/PortAudio/Snowboy）
├─ Dockerfile                 多阶段构建，构建时自动 clone 上游
├─ docker-compose.yml         单容器编排（host 网络 + 64MB / 0.5 CPU 限额）
├─ .dockerignore / .gitignore
├─ upstream/.gitkeep          可选：离线构建时放上游 checkout
├─ ha/custom_components/tmallgenie_bridge/   HA 自定义集成
│  └─ brand/icon.png, icon@2x.png           集成卡片图标
├─ ha/automations.yaml        基于集成的自动化示例
├─ tools/make_icon.py         重新生成品牌图标（Pillow，带完整注释）
├─ LICENSE / NOTICE           许可与致谢
└─ README.md
```

上游 SDK 由 Dockerfile 在构建阶段 `git clone --depth 1` 到 `/src/tmallgenie_open`，**不需要**手工准备同级目录。`CMakeLists.txt` 的 `-DTOP_DIR` 可覆盖上游路径。

## 部署

```bash
git clone https://github.com/dxfong/tmallgenie-bridge.git
cd tmallgenie-bridge
mkdir -p data
docker compose up -d --build
docker compose logs -f
```

或纯 docker：

```bash
DOCKER_BUILDKIT=0 docker build --network=host \
  --build-arg UPSTREAM_REF=main -t tmallgenie-bridge .
docker run -d --name tmallgenie-bridge --restart unless-stopped \
  --network=host -v "$PWD/data:/data" \
  --memory 64m --cpus 0.5 -e GENIE_HTTP_PORT=8080 tmallgenie-bridge
```

镜像按 `TARGETARCH` / `uname -m` 选预编译协议库：`lib/aarch64-ubuntu`（arm64）、`lib/ubuntu64`（amd64）、`lib/rpi`（armv7l）。已在 aarch64 + Docker 27.3.1（legacy builder）实测构建成功，产物二进制 1.4 MB。

> **网络说明**：构建与运行都建议 `host` 网络。实测自建 bridge 网络下 `g-aicloud.alibaba.com:443` 连接失败（`Failed to nopoll_conn_wait_until_connection_ready`），且部分代理环境下 apt/registry 不可达，因此 compose 里写了 `build.network: host` 与 `network_mode: host`。网络不受限的环境可改用 `ports: ["8080:8080"]` 并去掉 `network_mode`。
>
> **离线构建**：若构建机连不上 GitHub，把完整上游 checkout 拷进 `upstream/` 再构建，Dockerfile 会用本地副本覆盖 clone 结果（`COPY upstream/ /src/tmallgenie_open/`）。

## 绑定（一次性，用一个链接出二维码）

1. 浏览器打开 **`http://<HOST_IP>:8080/qrcode`** —— 一个链接即可看到二维码、状态、口令测试框。
2. 用**天猫精灵 App** 扫该二维码，按提示把这台虚拟音箱绑定为会员。
3. 绑定成功后二维码消失，`/health` 里 `account_authorized: true`。
4. 二维码来自 `QueryUserInfo` 返回的 `qrCode` 链接，容器内用 `qrencode` 现场生成 PNG，不依赖外部服务。启动后自动请求一次；也可 `curl http://.../bind` 手动刷新。

> `data/GenieAccount.json`（uuid + accessToken）与 `data/GenieMac.txt` 必须持久化，否则每次重启都要重新扫码。compose 已挂载 `./data:/data`。

## HTTP 接口

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/` `/qrcode` | HTML 面板：二维码 + 状态 + 口令发送表单 |
| GET | `/qrcode.png` | 绑定二维码 PNG |
| GET | `/api/qrcode` | JSON：qrcode / 状态 / 最近回复 |
| GET | `/api/reply` | JSON：`last_command`、`last_reply`、各自 age、`reply_seq`（每条云端回复递增）、`replies[]`（最近 16 条 `{seq,text,ts}`）、连接/授权状态（供 HA 轮询） |
| GET | `/health` | JSON 健康检查 |
| GET | `/bind` | 触发 `QueryUserInfo` 刷新二维码 |
| POST | `/say` | `{"text":"打开电热毯"}` → 注入口令 |
| GET | `/say?text=...` | 同上，便于 curl（需 URL 编码） |

可选环境变量 `GENIE_BRIDGE_TOKEN`：设置后请求需带 `X-Genie-Token` 头或 `?token=`。

> `GET /say?text=...` 是 curl / 浏览器快速测试接口，返回**裸 JSON**（`{"ok":true,"accepted":true,...}`，HTTP 202），正常现象，不是页面报错。HA 走 `POST /say`，只看状态码。

## 验证

```bash
curl -s http://<HOST_IP>:8080/health
curl -s http://<HOST_IP>:8080/api/qrcode
curl -s -X POST http://<HOST_IP>:8080/say \
  -H 'Content-Type: application/json' -d '{"text":"打开电热毯"}'
curl -s -X POST http://<HOST_IP>:8080/say \
  -H 'Content-Type: application/json' -d '{"text":"电热毯的温度调到三十"}'
curl -s 'http://<HOST_IP>:8080/say?text=%E7%94%B5%E7%83%AD%E6%AF%AF%E7%9A%84%E6%B8%A9%E5%BA%A6%E8%B0%83%E9%AB%98%E4%B8%80%E7%82%B9'
docker stats tmallgenie-bridge --no-stream
```

`/api/reply` 的 `last_reply` 取自 `AliGenie.Speaker - Speak` 命令的 `payload.text`，是**云端回复文本**，可判断口令是否被理解，不是设备状态。SDK 自带的 `NluResultListener` 依赖 `ListenResult` 前置命令，文本注入路径不会触发，因此桥接直接从命令监听器抓取。

## HA 自定义集成

把 `ha/custom_components/tmallgenie_bridge/` 拷到 HA 的 `custom_components/` 下，**重启 HA**，在「设置 → 设备与服务 → 添加集成」搜「天猫精灵桥接」。

配置页字段：

| 字段 | 说明 | 默认 |
|---|---|---|
| 容器 IP / 主机名 | 指向 tmallgenie-bridge 容器所在主机 | `127.0.0.1` |
| 容器端口 | 桥接 HTTP 端口 | `8080` |
| 访问令牌 | `GENIE_BRIDGE_TOKEN`，未设留空 | 空 |
| 回复轮询间隔 | `/api/reply` 轮询秒数 | `5` |

添加时会请求 `/health` 校验连通性。**只创建两个实体**：

| 实体 | 作用 |
|---|---|
| `text.genie_command` | 控制实体：文本框。输入口令即发送（`text.set_value` 也可用于自动化），**发完自动清空**，可重复发送完全相同的口令；属性 `last_command` / `sent_at` 保留记录 |
| `sensor.genie_reply` | 传感器：最后一条云端回复。属性含 `full_reply`、`last_command`、age、`reply_seq`、连接/授权状态 |

另发事件 `tmallgenie_bridge_reply`（字段 `text`、`last_command`、`reply_age_sec`、`reply_seq`），新回复到达即触发，自动化用 `platform: event` 监听。

> **相同回复、快速连发也不会漏**：连续问两次「现在几点」，云端可能返回完全相同的文本，且两条回复可能都落在一次 5 秒轮询间隔内。桥接用 `g_reply_history` 环形缓冲保留最近 32 条回复，`/api/reply` 返回最近 16 条 `replies[]`；集成遍历所有未见过的 `seq`，逐条发 `tmallgenie_bridge_reply` 事件并写 `logbook_entry`（名称「天猫精灵回复」）到 HA 活动记录。否则 `sensor.genie_reply` 状态不变、活动记录也不会出现第二次回复。

自动化最简写法：

```yaml
- service: text.set_value
  target:
    entity_id: text.genie_command
  data:
    value: "打开电热毯"
```

更多示例见 `ha/automations.yaml`（开关、中文数字温度映射、回复事件播报）。**不需要** `rest_command` 或 `rest` sensor，也不需要改 `configuration.yaml`。

> **为什么发完会清空**：HA 前端 `hui-text-entity-row` 只在输入值 `!== stateObj.state` 时才调 `text.set_value`，且把输入框 `.value` 绑定到 `stateObj.state`（Lit 仅在**绑定值变化**时才写 DOM）。若把上次口令留在实体状态里，再次输入一字不差的文本不会触发 `change`。
> 集成把实体当作**命令输入框**：发送后 state 先置为本次口令（真实状态变化 → 活动记录显示该指令、Lit 提交新绑定值），约 0.8 秒后再置为 `""`（又一次真实状态变化 → Lit 把输入框清空）。下一次输入相同口令必然是值变化。清空回调必须带 `@callback`，否则 `async_call_later` 把它当 executor 任务，在工作线程调用 `async_write_ha_state` 会被 HA 线程安全校验拒绝，清空永远不发生。
> 后端 `text.set_value` 服务本身**没有去重**，自动化里重复发同一文本一直是可行的；`last_command` / `sent_at` 属性在清空后仍保留上次口令。每次发送会在活动记录产生两条（指令 + 清空），属正常。

> HA sensor 状态值上限 255 字符，状态里已截断；完整文本在属性 `full_reply` 或 `/api/reply`。

### 集成图标

Home Assistant 2026.3 起，自定义集成可以自带品牌图片，放在集成目录的 `brand/` 下，由 `/api/brands/integration/{domain}/{image}` 提供，**本地图片优先于 brands CDN**，无需向 `home-assistant/brands` 提 PR、无需改 `manifest.json`。本仓库已附带：

| 文件 | 尺寸 |
|---|---|
| `brand/icon.png` | 256×256（规范要求） |
| `brand/icon@2x.png` | 512×512（hDPI） |

图案是原创的「虚拟智能音箱」橙红徽章，不含天猫精灵官方商标，也不使用 HA 品牌素材（自定义集成禁止）。`dark_icon.png` / `logo.png` 未提供时，brands 视图自动回退到 `icon.png`。

```bash
# 重新生成（需 Pillow）
python tools/make_icon.py
```

**注意**：`has_branding` 是 HA loader 启动时扫描目录得到的缓存属性，新增 `brand/` 后必须**重启 HA** 才生效；浏览器若仍显示旧占位图，强刷（Ctrl+F5）一次。可用普通 HA 令牌验证：

```bash
curl -H "Authorization: Bearer <HA_TOKEN>" \
  http://<HA_HOST>:8123/api/brands/integration/tmallgenie_bridge/icon.png -o icon.png
```

返回 200 `image/png` 且字节数与仓库文件一致即为本地图标；若明显更小，则是 CDN 占位图。

## 资源实测（aarch64，2026-12-30）

| | 预测 | 实测 |
|---|---|---|
| 镜像 | 40–70 MB | **77.7 MB**（ubuntu:22.04 基础层 + qrencode/curl；二进制仅 1.4 MB） |
| 内存 | 10–25 MB | **2.4–4.0 MiB**（`docker stats`） |
| CPU | <1% | **0.86–1.56%** |
| 磁盘 | ~1 KB | `GenieAccount.json` 96 B + `GenieMac.txt` 17 B |
| 网络 | 1 条出站 WebSocket | 已连 `g-aicloud.alibaba.com:443`，心跳 20s |

单容器单进程：C HTTP 服务 + SDK 核心 + dummy vendor adapter + 认证状态，没有独立"认证程序"。已设 `mem_limit: 64m` / `cpus: 0.5` 兜底，实测远低于上限。

## 已验证项

- [x] ARM64 构建成功（CMake 链接 `lib/aarch64-ubuntu/libtmallgenie_protocol.a`）
- [x] 容器启动、访客激活、网关连接、心跳
- [x] `GET /health`：200，`gateway_connected=true` / `account_authorized=true`
- [x] `GET /qrcode.png`：200 `image/png` 686 B（qrencode 现场生成）
- [x] `GET /api/qrcode`：返回真实绑定链接 `https://h5.bot.tmall.com/download?action=addDevice&uuid=...`
- [x] `POST /say {"text":"打开电热毯"}`：202；日志 `OnTextRecognize: 打开电热毯`
- [x] 账号/MAC 持久化；重启后沿用同一 uuid / 二维码链接
- [x] host 网络 + compose 下重启复验：`/health` 全 true，`POST /say` 202
- [x] **扫码绑定会员 + 真实设备控制已生效**：天猫精灵 App 扫 `/qrcode` 绑定后，`/say?text=打开电热毯` 返回 202 且设备实际动作（2026-12-30 用户实测确认）
- [x] 云端回复文本抓取：`/api/reply` 返回 `last_command` + `last_reply`
- [x] HA 自定义集成：配置流创建条目 → 生成 `text.genie_command` / `sensor.genie_reply`
- [x] 文本框闭环：HA 调 `text.set_value` 写入「现在几点」→ `sensor.genie_reply` 变为「现在已经是凌晨一点二十分」

> 修复记录：`GnService_Init()` 用已持久化凭证直接置 `isAccountAuthorized=true` 但不发
> `GENIE_STATUS_Authorized` 通知；桥接最初只靠状态监听，导致重启后误判未授权并挡掉
> `/say`。现已按凭证初始化状态，并把 `/say` 硬门槛收敛为仅网关连接（SDK 内部仍做权威校验）。

## 风险与未实测项

- **默认 biz**：`GENIE_BIZ_*` 留空时用 SDK 内置默认 biz，多人共用可能被阿里检测封杀；稳定使用需天猫精灵 AI 平台企业认证后填自己的 biz。这是目前唯一长期不确定性。
- **无设备状态回读**：口令发出即返回 202，HA 不知道设备是否真的执行；`sensor.genie_reply` 只是云端**回复文本**，不是设备状态。NLU 误解时可看它或 `tmallgenie_bridge_reply` 事件。
- **上游协议闭源**：`libtmallgenie_protocol.a` 为预编译库，README 明确「精灵协议不开源」；本项目无法提供设备级控制 API。
- **合规**：上游 README 声明仅用于个人研究学习、不可商用；本项目同样仅供个人研究学习。
