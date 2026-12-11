# 部署 / 升级 Runbook（florrio-world 自建服）

适用环境：`202.189.6.4`（Windows Server + WSL1 Ubuntu-24.04），入口 `https://202.189.6.4:8443`。
每次升级都必须走完「备份 → 迁移 → 构建 → 切换 → 验证」，顺序不可颠倒。

## 0. 目录约定

```
~/florrio-vN                 第 N 版运行目录（当前 = florrio-v3）
~/backups/<时间戳>/          该次升级前的 data/local 全量副本
~/backups/<时间戳>-full.tgz  该次升级前的 data 打包
~/backups/LAST_STAMP         最近一次备份时间戳
~/florrio-tls/certs-ip/      ECDSA 自签证书（8443 用）
~/florrio-world/build/world/native/_deps/world_boost-src   Boost 离线缓存来源
```

## 1. 备份（必须先做）

```bash
STAMP=$(date +%Y%m%d-%H%M%S)
mkdir -p "$HOME/backups/$STAMP"
cp -a "$HOME/florrio-vN/data/local/." "$HOME/backups/$STAMP/"
tar czf "$HOME/backups/$STAMP-full.tgz" -C "$HOME/florrio-vN" data
echo "$STAMP" > "$HOME/backups/LAST_STAMP"
```

## 2. 取新代码并铺开（不要覆盖旧目录）

在本地（有 GitHub 访问的机器）拉取、按 LF checkout、打包上传：

```bash
git clone https://github.com/xcx0902/florrio-world.git fw-up
cd fw-up && git config core.autocrlf false && git rm -r --cached . -q && git reset --hard -q origin/main
tar czf fw-vN.tgz .
scp -P 2222 fw-vN.tgz administrator@202.189.6.4:C:/Users/Administrator/fw-vN.tgz
```

服务器上：

```bash
cp /mnt/c/Users/Administrator/fw-vN.tgz ~/fw-vN.tgz
rm -rf ~/florrio-vN && mkdir -p ~/florrio-vN
tar xzf ~/fw-vN.tgz -C ~/florrio-vN
```

> 必须用 LF 重签出：CRLF 会让 `reference/*/manifest.json` 的 sha256 对不上，`serve.mjs` 直接拒绝启动。

## 3. 迁移数据库（整库拷贝 = 账号/背包/装备/密码/管理员全保留）

```bash
mkdir -p ~/florrio-vN/data/local
cp ~/florrio-v(N-1)/data/local/guests.sqlite{,-wal,-shm} ~/florrio-vN/data/local/ 2>/dev/null
```

## 4. 构建

```bash
cd ~/florrio-vN
mkdir -p build/world/native/_deps
cp -a ~/florrio-world/build/world/native/_deps/world_boost-src build/world/native/_deps/
npm ci
npm run protocol:generate        # 缺这步 CMake 报 Stale protocol binding
cmake -S . -B build/world/native -DCMAKE_BUILD_TYPE=Release
cmake --build build/world/native --target world_host --parallel 4
npm run compile:world && npm run compile:map && npm run catalog:generate
```

### 必打补丁（`ops_patches_v3.py`，带 `.opsbak` 备份）

| 文件 | 原因 |
|---|---|
| `server/sim/entity_store.cpp` | 补 `#include <utility>`，否则 GCC 13 报 `std::as_const` 未定义（上游多次漏写） |
| `tools/client/serve.mjs` | WS Origin 只比 host（前面有 TLS 前置时必须） |
| `tools/client/serve.mjs` | 账号接口超时 10s→30s（scrypt 在 WSL1 上慢，否则注册报网络异常） |
| `server/world/petal_abilities.cpp` | 防御时也能攻击 |
| `server/world/world_instance.hpp` + `mob_ai.cpp` + `combat.cpp` | 召唤物死亡不掉落 |
| `server/world/world_instance.cpp` | 卸下召唤花瓣 → 召唤物立即消失 |

## 5. 切换

```bash
# 先停守护，避免旧版本被拉起来抢端口
schtasks.exe /End /TN "florrio-keeper-check"; schtasks.exe /End /TN "florrio-src2"
pkill -f 'watchdog.sh|keepalive.sh|serve.mjs|world_host|tlsfront.mjs'
sleep 5

# 再刷新一次数据库（抓取切换前最后几秒的新账号）
cp ~/florrio-v(N-1)/data/local/guests.sqlite* ~/florrio-vN/data/local/

cd ~/florrio-vN
WORLD_PREVIEW_HOST=127.0.0.1 WORLD_PREVIEW_PORT=8490 setsid nohup node tools/client/serve.mjs >> logs/server.log 2>&1 &
sleep 20
CERT_DIR=$HOME/florrio-tls/certs-ip LISTEN_PORT=8443 BACKEND_PORT=8490 \
  setsid nohup node $HOME/florrio-tls/tlsfront.mjs >> logs/tls.log 2>&1 &
```

更新看门狗指向新目录（`.cmd` 改 `cd /home/florrio/florrio-vN`），然后

```bash
schtasks.exe /Run /TN "florrio-keeper-check"
```

## 6. 验证清单

```bash
curl -sSk -o /dev/null -w '%{http_code}\n' https://202.189.6.4:8443/world/health   # 期望 200
curl -sSk -o /dev/null -w '%{http_code}\n' https://202.189.6.4:8443/                # 200
# WS 升级（期望 101）
curl -sSk -o /dev/null -w '%{http_code}\n' -H 'Connection: Upgrade' -H 'Upgrade: websocket' \
  -H 'Sec-WebSocket-Version: 13' -H 'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==' \
  -H 'Origin: https://202.189.6.4:8443' https://202.189.6.4:8443/world/socket/world-map-0
# 注册（期望 201）
printf '{"username":"deploycheck","password":"test12345"}' > /tmp/r.json
curl -sSk -X POST https://202.189.6.4:8443/world/accounts/register \
  -H 'Content-Type: application/json' --data-binary @/tmp/r.json -w '\n%{http_code}\n'

# 数据行数（服务运行中要先拷副本再读，WSL1 直连会 locking protocol）
cp data/local/guests.sqlite /tmp/chk.sqlite
python3 - <<'PY'
import sqlite3
db = sqlite3.connect('/tmp/chk.sqlite')
for t in ('profiles', 'inventory', 'equipment', 'account_passwords'):
    print(t, db.execute(f'select count(*) from {t}').fetchone()[0])
print('admins', db.execute('select count(*) from guests where is_admin=1').fetchone()[0])
PY
```

## 7. 回滚

```bash
schtasks.exe /End /TN "florrio-keeper-check"
pkill -f 'watchdog.sh|keepalive.sh|serve.mjs|world_host|tlsfront.mjs'
cp ~/backups/$(cat ~/backups/LAST_STAMP)/* ~/florrio-v(N-1)/data/local/
cd ~/florrio-v(N-1) && （按第 5 步启动）
```

## 已知坑

- WSL1 下数据库被服务占用时，外部 sqlite3 会报 `locking protocol`，一律先 `cp` 副本再读
- `cmake --build` 不总是重编改过的文件，改完源码要 `rm` 对应 `.o`
- `--target world_host` 而非 `all`（`tests/` 里有编译不过的用例）
- GitHub 在服务器上不可达，Boost 与源码都要从外部机器带过去
- 计划任务 `florrio-keeper-check` 每 1 分钟检查 health，非 200 就重建整条链路
