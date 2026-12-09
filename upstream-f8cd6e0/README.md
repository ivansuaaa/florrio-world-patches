# 上游 f8cd6e0 部署改造（2026-12-09）

基线：https://github.com/xcx0902/florrio-world @ f8cd6e0 `feat: independent account register tool`

## 覆盖到上游同名路径的改动

| 文件 | 改动 |
|---|---|
| server/sim/entity_store.cpp | 补 `#include <utility>`（上游漏写，GCC 13 报 `std::as_const` 未定义） |
| server/store/guests.cpp | 新号礼包改为 **5 个 Common Basic + 1 个 Super Mimic**（type=93, rarity=7），Mimic 自动装 1 号槽；不再发 Rose |

## 部署要点（非常规，必须照做）

1. `reference/` 被上游 .gitignore 排除，必须单独提供三份快照：
   - `reference/52618cae/`（embedded/m28n.json、exports/petals.jsonl）—— 世界地图源
   - `reference/c9b02d71/`（embedded/maps/garden.tmj）—— garden 地图源
   - `reference/8dc46ade/`（client.js / client.wasm）—— 客户端本体
2. 构建顺序：
   ```
   npm ci
   npm run protocol:generate      # 否则 CMake 报 Stale protocol binding
   cmake -S . -B build/world/native -DCMAKE_BUILD_TYPE=Release
   cmake --build build/world/native --target world_host --parallel 4
   npm run compile:world && npm run compile:map && npm run catalog:generate
   ```
3. Boost 需离线缓存（GitHub 被墙）：把旧 build 的 `_deps/world_boost-src` 拷到新 build 目录。

## 账号系统（上游原生）

- `POST /world/accounts/register`  body `{"username","password"}` → 201 `{username,token,url}`
- `POST /world/accounts/token`     body 同上 → 200；401 invalid-credentials
- `POST /world/accounts/verify`    body `{"token"}` → 204 / 401
- 密码：scrypt N=32768 r=8 p=1 dkLen=32，16 字节盐，hex 存储，表 `account_passwords(account,scheme,salt,digest)`，scheme=`scrypt/1`，密码长度 8~128

## 本次线上迁移记录

- 保留账号：`ivan`（account 44ccc5b2…，1044 行库存，116 种花瓣 × 9 档含 Eternal × 每档 10）
- ivan 密码设为 `120302aa`（直接写入 scrypt 行）
- 其余 787 个 profile 及其 inventory/equipment/passkeys 全部清除
- 运行方式：`serve.mjs`(8490) + `tlsfront.mjs`(8443, ECDSA 自签 IP 证书) + `world_host`
