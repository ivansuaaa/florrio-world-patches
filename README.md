# florrio-world 部署改造补丁（自建服）

本仓库是 `xcc0902/florrio-world` 在**公网自建服务器**上跑起来所做的全部改造，按文件给出，可直接覆盖到上游仓库同名路径。

## 运行环境

- 宿主：Windows Server（NAT 只放通 8443/2222/33515），Ubuntu-24.04 on WSL1
- 入口：`https://202.189.6.4:8443`（IP 直连 + 自签证书，绕开国内对未备案域名的 SNI 重置）
- 常驻：Windows 计划任务 `florrio-world` → `wsl bash supervise.sh ip`，30s 巡检

## 改动清单

### 1. `server/app/session.cpp`

- 会话创建改为 `guests_.grant_supers_once(identity, join_super_petals)`（只发一次）
- 掉落投影两处过滤：初始快照 + 每帧投影都剔除 `owner_life != state.life` 的 drop（别人的掉落不可见）

### 2. `server/store/guests.cpp` / `guests.hpp`

- `grant_supers_once()`：按名字持久化的新手礼包
  - 解析名字（profile.name → 待认领队列 `data/local/pending-names.txt`，优先 token 匹配，否则取最新一条）
  - 名字↔归属 token 表 `data/local/name-owners.txt`；同名的后续会话直接把归属账号的背包/装备整份拷过来，不再重新 roll
  - 只有在没有稀有度 > 0 的物品时才发放 20 个随机 Super
  - 候选池排除 `104`、`93 Mimic`、`108 Sacrifice`
  - 名字为 `ivan` 时额外发放全部花瓣（1..117，Super）
- `claim_pending_name()`：独立的名字认领入口（保留备用）
- 数据目录用 `/proc/self/exe` 推导（`<repo>/data/local`），不再依赖进程工作目录

### 3. `server/world/world_instance.cpp`

- `collect_drops()` 增加归属判断：`if (drop.owner.valid() && drop.owner != player.life) continue;`

### 4. `server/world/combat.cpp`

- 怪物死亡时按**每个贡献伤害的玩家**各生成一份掉落（掉落归属绑定该玩家当前生命）

### 5. `tools/client/serve.mjs`

- 反代/静态服务增加：
  - `WORLD_PUBLIC_ORIGIN` 作为 Passkey origin 与 WS Origin
  - `POST/GET /local/register`、`/local/login`：名字+密码注册登录（`data/local/accounts.json`，salt+sha256）
  - `/local-gate.js` 静态资源与页面注入（在 `client.js` 之前）
  - 向 `world_host` 传 `WORLD_PENDING_NAMES` / `WORLD_NAME_OWNERS` 绝对路径
  - 客户端运行时修补：把 `R(location.hostname)` 强制改为 `"localhost"`（该 build 的 `adapt.mjs` 未覆盖这条桥，否则非 localhost 一律黑屏）

### 6. `web/local-gate.js`

- 2 秒提示自动消失 → 注册/登录面板（名字 + 密码）
- 键盘事件守卫：客户端在 window/document 上的按键监听会 `preventDefault`，浮层内输入框直接跳过
- 登录后自动进游戏：**必须派发 `TouchEvent`**（合成鼠标/指针事件会被客户端忽略）
- 屏蔽第三方登录（passkey / Discord / Apple）：拦 `window.open`、`<a>`、iframe 指向 florr.io / discord / appleid / xsolla
- 尝试用 `crypto.getRandomValues` 截获客户端生成的游客 id（未完全生效，客户端 id 由 wasm 内部生成）

### 7. 运维脚本

| 文件 | 作用 |
|---|---|
| `run-public.sh` | 启动模式：`local` / `domain` / `tunnel` / `stop` |
| `supervise.sh` | 前台守护，30s 巡检并自愈 |
| `enable_ip.sh` | IP + 自签证书 + 443/8443 TLS 前置 |
| `enable_domain.sh` | DuckDNS + Let's Encrypt（DNS-01）签发与启动 |
| `setup_domain.sh` | 域名 + 证书 + 启动一条龙 |

## 已知问题

1. **客户端每次加载都会重新生成游客 id**（wasm 内部 RNG），因此身份持久化只能按**名字**做。队列认领在多人同时注册时可能拿错名字，正在改为「认领后校验并归还」。
2. 国内节点对未备案域名做 SNI 重置（实测 2222/33515/8443 全端口），所以域名方案必须走备案或 Cloudflare 隧道；当前用 IP + 自签证书。
3. `cmake --build` 有时不重编 `guests.cpp`，改动后需 `rm` 对应 `.o` 再编。
