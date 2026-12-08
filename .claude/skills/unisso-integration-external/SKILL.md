---
name: unisso-integration-external
description: 把外部平台（第三方应用）接入 UniSSO 跳转授权（OAuth2 授权码 + PKCE S256 + 同意页）。覆盖自助注册、授权、换 token、userinfo、错误契约、部署守则与验收清单。
---

# UniSSO 外部平台跳转授权接入

外部平台（third-party）接入 = 标准 OAuth2 授权码流程：用户**跳转**到 unisso 登录 → **每次授权都出同意页** → 带 `code` 跳回本平台 → 后端换 token → 取 userinfo。
UniSSO 只负责身份（sub/sse_sub/internal/name/email/picture/roles）；权限与角色由各平台自行判定。

> 与**内部平台无感登录**的区别：外部应用**不能**使用 M2M `password/verify`（调用只会返回 `403 password_verify_forbidden`），也**不会**静默通过——必须走下面的跳转授权，且**每次**授权都展示同意页（`auto_approved` 恒为 false）。

## 前置

1. **任何已登录账号**（不限于学院成员）都可在 https://sso.ssemarket.cn/developer 点「注册接入」自助创建对外应用，**提交即生效**（无审核，直接 `status=approved`，每账号至多 20 个应用）。内接应用的创建入口只用于内部平台；超级管理员可事后在 `/admin/apps` 暂停或删除。
2. 拿到 `client_id` 与 `client_secret`（secret 只在生成时显示一次）。
3. 登记 **`redirect_uris`**：逐字符精确匹配，含 scheme/host/port/path；必须是 `https://`（或 `http://localhost` 用于本地开发）；未登记的回调地址会被直接拒绝（`invalid_redirect_uri`）。
4. 登记 **`allowed_scopes`**（白名单：`openid, profile, profile:username, profile:name, profile:avatar, profile:student_id, email, roles, sse_identity`）。**需要 `sse_sub` 的应用必须显式申请 `sse_identity`**（见下文凭证说明）。
5. **凭据唯一可信来源是运行实例的 env**；仓库里的 env/compose 值视为可能过期——重建容器/进程前先从运行实例取（docker inspect / /proc/PID/environ）。
6. `client_secret` **只在后端持有**，绝不能下发到浏览器/前端。

## 授权码流程

### 1) 生成 PKCE（S256，必填）

- `code_verifier`：43–128 位 `[A-Za-z0-9-._~]` 随机串。
- `code_challenge = base64url(sha256(code_verifier))`，**去掉 padding**，长度恰为 **43** 字符。
- `code_challenge_method=S256`（其他方式一律拒绝）。

### 2) 跳转授权（浏览器 302）

```
GET https://sso.ssemarket.cn/authorize
  ?client_id=...
  &redirect_uri=...            # 必须与登记值完全一致
  &response_type=code
  &scope=openid profile:name email
  &state=...                   # 自己生成，回调时校验
  &code_challenge=...
  &code_challenge_method=S256
  &nonce=...                   # 可选
```

- `/authorize` 是**前端路由**（不是 API）；未登录会先跳登录页，随后进**同意页**。
- 同意页数据来自 `GET /api/oauth/authorize/context`（返回应用名、scope 列表、可选账号），提交同意/拒绝走 `POST /api/oauth/authorize`。
- 同意 → `302 {redirect_uri}?code=...&state=...`；拒绝 → `302 {redirect_uri}?error=access_denied&state=...`。
- **`redirect_uri` 与 `state` 必须原样带回并校验**（防 CSRF/开放重定向）。

### 3) 换 token（后端，POST）

```
POST https://sso.ssemarket.cn/api/oauth/token
Content-Type: application/x-www-form-urlencoded

grant_type=authorization_code
&code=...
&redirect_uri=...          # 与授权时一致
&client_id=...
&client_secret=...
&code_verifier=...
```

响应：

```json
{"access_token":"...","token_type":"Bearer","expires_in":3600,
 "refresh_token":"...","scope":"openid profile:name email",
 "sso_sub":"...","id_token":"..."}
```

- **`code` 是一次性的**：重复使用 → `invalid_grant`。
- 支持 `refresh_token`；`client_credentials` 仅内接应用可用，外部应用只用授权码 + refresh。

### 4) 取用户信息

```
GET https://sso.ssemarket.cn/api/oauth/userinfo
Authorization: Bearer <access_token>
```

claims（按已授权的 scope 裁剪）：`sub`/`sso_sub`、`preferred_username`、`name`、`picture`、`student_id`、`email`+`email_verified`、`roles`、`internal`。

- **`sse_sub`（集市身份标识）现改为按 scope 返回**：只有应用被授予 `sse_identity` scope 时，userinfo 与 token 响应里才会出现 `sse_sub`；未申请该 scope 的应用**拿不到**此字段（这是相对旧契约的**破坏性变更**，依赖 `sse_sub` 的 RP 须补申请 `sse_identity`）。`sub`/`sso_sub` 是任何应用都会拿到的不透明账号 ID。

- `profile` 是 legacy 别名，会展开为 `profile:username/profile:name/profile:avatar/profile:student_id`；建议**显式申请**子 scope，同意页更精确。
- `groups` / `organizations` 已移除，不要依赖。
- 实际授予 = 你申请 ∩ 应用 `allowed_scopes`，并强制包含 `openid`。

## 存量用户迁移（密码上游 / Password Upstream）

**场景**：你的平台已有一批自己的账号（本地密码库），想让这批人直接用同一套账密登录 UniSSO——不必先去 sso 注册再回来绑定。接入后**两条路径并行**，各管一段：

| | 路径 A：跳转授权（上文标准流程） | 路径 B：密码上游（本节） |
|---|---|---|
| 谁验证密码 | UniSSO 自己的账号库 | **你的平台**（UniSSO 打代理） |
| 何时用 | 用户已有 UniSSO 账号 / 新用户注册 | 老用户**第一次**在 UniSSO 输入你平台的账密 |
| 你要做的事 | 只做 RP（标准 OAuth2） | 额外暴露一个内部 verify 端点 |
| 迁移效果 | 正常登录 | 首次登录即完成「绑定或建号」，之后本地直登，**不再调用你的平台** |

```
用户在 sso 登录页输入 (login, password)
        │
        ├─ UniSSO 本地库命中 ──────────→ 直接登录（不发任何代理调用）
        ├─ 集市 SSE 上游命中 ──────────→ 院内账号登录
        └─ 遍历密码上游（含你的平台）
              │  POST {api_base}{verify_path}   ← 密钥头
              ├─ 401 密码错误 → 记一次失败，继续下一上游
              └─ 200 验证通过 → 三级匹配：
                    ① user_identities(provider=你的id) 已绑定 → 直接登录
                    ② 同 email 已有 UniSSO 账号   → 绑定 + 采纳该密码
                    ③ 都没有                      → JIT 建 UniSSO 新账号
                  此后该用户密码归 UniSSO（本地库），不再走代理
```

**重要语义**：路径 B 只在「本地不命中」时触发——即用户一旦登录成功过一次（密码被采纳），后续登录是纯本地的。你的 verify 端点只会收到**尚未迁移**用户的密码。

### 1) 你要实现的 verify 端点（应用侧）

```
POST {api_base}{verify_path}        # 仅集群内网可达即可，不必暴露公网
Content-Type: application/json
X-Upstream-Proxy: <与 UniSSO 约定的共享密钥>     # 头名可配置

{"login": "<用户输入的邮箱或用户名>", "password": "<明文密码>"}
```

响应（**账号 id 允许 JSON 数字或字符串**，两种都会被接受）：

```json
// 验证通过
{"code": 200, "account": {"id": 106, "email": "user@sysu.edu.cn", "username": "alice"}}

// 账号不存在 / 密码错误（用户视角必须是普通"登录失败"）
{"code": 401, "msg": "invalid_credentials"}

// 账号被封禁（建议，UniSSO 视为验证失败）
{"code": 403, "msg": "banned"}
```

实现要点：
- **常量时间比较密钥头**（如 `crypto.timingSafeEqual`），不要 `==`。
- **独立限流**（如 300 次/10min/来源 IP），与你自己登录接口的限流分开。
- 只返回 id/email/username 概要，**不要**返回 token、hash 或其他字段。
- login 字段按你自己的判别习惯处理（email OR username 均可；UniSSO 不做 `@` 门控）。

### 2) 配置接入（UniSSO 管理员侧）

上游列表是**实例级配置**（不占你的应用配额，管理员操作）。提供两种注入方式：

```jsonc
// 方式一：env UPSTREAMS_JSON（适合 docker/compose 注入）
UPSTREAMS_JSON='[{"id":"myapp","api_base":"http://group-myapp.clouds.svc:8080",
  "verify_path":"/internal/unisso/verify","proxy_secret":"...","auth_header":"X-Upstream-Proxy"}]'

// 方式二：UPSTREAMS_FILE 指向同构 JSON 文件
// （supervisor 的 environment= 值内无法嵌引号，用这种方式）
UPSTREAMS_FILE=/path/to/upstreams.json
```

字段：`id`（provider 名，写进 `user_identities.provider`，全局唯一建议用你的应用名）、`api_base`、`verify_path`（默认 `/internal/unisso/verify`）、`proxy_secret`（必填）、`auth_header`（默认 `X-Upstream-Proxy`）。**缺 id / api_base / proxy_secret 的条目会被直接丢弃**——没有密钥的 verify 端点等于公开密码预言机。

### 3) 匹配与冲突规则

- 邮箱两边统一 lowercase 后比较；username 大小写不敏感（两边库都是 `utf8mb4_unicode_ci`）。
- **email 命中即绑定**：你的用户用注册邮箱在 UniSSO 已有账号时，首次上游登录会把两个账号绑成同一身份，并且 UniSSO 侧密码**更新为用户刚输入的这一个**（因为刚由你的平台验证过）。要拒绝该行为请提前和管理员沟通——默认策略就是「密码采纳」。
- JIT 建号时 username 撞名自动回退 `{id}_{账号id}`；无邮箱的用户分配 `{账号id}@{id}.local` 占位邮箱。
- 一个上游账号只能绑定一个 UniSSO 用户（`user_identities` 唯一）；反向冲突返回 `403 upstream_bind_conflict`。
- 撤销 / 解绑：走 UniSSO 个人中心的身份管理（`GET /api/identities` / `DELETE /api/identities/{id}`）。

### 4) 验收清单（迁移）

- 未迁移老用户：在 sso 直接输你平台账密 → 登录成功，`user_identities` 出现 `(provider=你的id, provider_user_id=账号id)`
- 同 email 已有 UniSSO 账号：登录后绑定，且旧 UniSSO 密码被替换为新输入的
- 第二次登录：**本地命中**（你的 verify 端点收不到第二次调用，可用日志验证）
- 密码错误：普通 401 提示，不泄漏「该账号在上游存在」
- 无密钥调用你的 verify 端点：401 拒绝
- 迁移稳定后想停止代理：删掉 UPSTREAMS 配置即可，已绑定/已建的账号不受影响

## 错误契约

| 端点 | 情况 | 返回 |
|---|---|---|
| `/authorize`（跳转前校验） | 参数/客户端/回调/scope 不合法 | **JSON 400**，`invalid_request` / `invalid_client` / `invalid_redirect_uri` / `unsupported_response_type` / `invalid_scope`（**不重定向**） |
| `POST /api/oauth/authorize`（用户拒绝） | 用户点"拒绝" | `200 {redirect_url}`，其中 `error=access_denied&state=...` |
| `POST /api/oauth/token` | code 缺失/过期/已用 | `invalid_grant` |
| `POST /api/oauth/token` | `client_id`/`secret` 不对 | 401 `invalid_client` |
| `GET /api/oauth/userinfo` | token 无效/过期 | 401 `invalid_token` |
| `POST /api/oauth/introspect` | 客户端鉴权通过、token 无效/为空 | `200 {"active":false}` |

- 应用 `status` 不是 `approved` ⇒ 授权直接失败（申请中/被拒的应用不可用）。

## 部署守则

1. `client_secret` 必须 **bcrypt（`$2b$12$...`）** 存储；明文 secret 在任何 v2 校验路径下都匹配不上（历史事故主因）。
2. 重建/重启后必须跑部署自检：用本平台 client 真实调一次 `POST /api/oauth/introspect`（带 client_id/secret、token 留空）必须 `200 {"active":false}`，否则回滚镜像。**不要**用假 code 打 token 端点来自检——那只会得到 `invalid_grant`，探不到客户端鉴权。
3. 排查授权失败先看 unisso 日志里的 `client=` / `kind=` 行，再对着上面的错误表定位。
4. 回调地址多入口（多域名/多端口）时，**每个入口发出的 `redirect_uri` 都要在登记表内**。

## 验收清单

- 未登录：跳转 `/authorize` → 登录页 → 登录后进同意页
- 同意：回调带回 `code`+`state`；换 token 成功；userinfo 字段正确
- 拒绝：回调带回 `error=access_denied`，平台优雅处理（不 500）
- code 复用：第二次换 token 得 `invalid_grant`
- 错 secret：`introspect` / `token` 得 401 `invalid_client`
- 未登记的回调地址：授权被拒 `invalid_redirect_uri`
- 多入口逐个走通（每个 origin 的 redirect_uri 均被接受）

## 机器可读入口与边界（给编码助手）

- 站点级索引：`GET https://sso.ssemarket.cn/llms.txt`
- 本规范（热更，永远以此为准）：`GET https://sso.ssemarket.cn/api/public/docs/skill?kind=external`
- 端点 / scope 目录（JSON）：`GET https://sso.ssemarket.cn/api/public/docs`
- 人类文档页 `/developer`、`/docs` 是单页应用：若你的抓取只得到空 HTML 外壳，请改在请求头带 `Accept: text/markdown`（会直接返回本规范），或直接读上面的 skill URL。
- **能力边界（别假设存在）**：本服务**不提供** RP-initiated logout（无 `end_session_endpoint`），也**没有** RFC 7009 令牌吊销端点（discovery 中均未声明）。`access_token` 短时效（`expires_in=3600`）；要让某用户的授权失效，走「撤销授权」`DELETE /api/consents/{id}`，或让用户改密 / 登出。切勿在代码里假设有 `revocation_endpoint`。
