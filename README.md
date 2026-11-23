<div align="center">

# ocserv-decoy

**让 ocserv 看起来像一个普通网站，并把日志可靠地落到按天滚动的文件里**

![license](https://img.shields.io/badge/license-GPL-blue)
![platform](https://img.shields.io/badge/platform-Linux-lightgrey)
![language](https://img.shields.io/badge/language-C-555555)
![based on](https://img.shields.io/badge/based%20on-ocserv-2ea44f)
![layer](https://img.shields.io/badge/layer-HTTP-orange)

[快速开始](#快速开始) · [典型配置](#典型配置) · [配置项](#配置项) · [行为说明](#行为说明) · [日志](#日志) · [编译与部署](#编译与部署) · [常见问题](#常见问题)

</div>

给 [ocserv](https://gitlab.com/openconnect/ocserv) 增加两项能力的补丁：

1. **伪装的 HTTP 面**：非 VPN 客户端（浏览器、curl、扫描器）访问服务器时，看到的是一个普通网站，而不是 ocserv 的登录 XML、`X-Transcend-Version` 头和 `webvpncontext` cookie。
2. **按天滚动的文件日志**：日志写入可配置的目录，当前日志固定叫 `ocserv.log`，每天零点自动归档为带日期的文件，并可按天数清理。

所有新功能都有配置开关，不设置时行为与原版一致（GET 的伪装除外，见“行为说明”）。

> [!IMPORTANT]
> **这个项目是什么、不是什么**
>
> 它去掉的是“用浏览器或 curl 一访问就能认出是 ocserv”的 HTTP 层特征。它**不是**防封方案：TLS 握手、证书、隧道流量特征和 IP/端口封锁都不在它的范围内。

---

## 目录

1. [功能概览](#功能概览)
2. [效果一览](#效果一览)
3. [交付文件](#交付文件)
4. [快速开始](#快速开始)
5. [典型配置](#典型配置)
6. [配置项](#配置项)
7. [行为说明](#行为说明)
8. [日志](#日志)
9. [编译与部署](#编译与部署)
10. [部署后自检](#部署后自检)
11. [常见问题](#常见问题)
12. [回滚](#回滚)
13. [许可证](#许可证)

---

## 功能概览

| 功能 | 说明 |
|---|---|
| 🎭 伪装首页 | 非 VPN 客户端的 GET `/` 返回你自己的 HTML 页面（或内置占位页） |
| 🧱 nginx 风格错误页 | 404、401、500 的页面和头部（`Server`、`Date`、`Content-Type`）模仿 nginx |
| 🔒 POST 收紧 | 可选：非 VPN 客户端的 POST 一律 500；POST 只允许 `/`、`/auth` 等少数路径 |
| 🔍 非客户端请求日志 | 记录谁在用浏览器 UA 或奇怪的 UA 访问，包括客户端 IP、路径和 UA |
| 🗂️ 文件日志 | 写入 `log-dir`，当前日志 `ocserv.log`，零点归档，可按天数清理 |
| ✅ 归档结果可见 | 每次归档成功或失败都会在日志里留下一条记录 |

---

## 效果一览

| 访问者 | 请求 | 看到什么 |
|---|---|---|
| 🌐 浏览器 / curl / 扫描器 | GET `/` | 你的伪装页，`Server: nginx`，没有 `X-Transcend-Version` 和 `webvpncontext` |
| 🌐 同上 | GET `/auth`、`/admin` 等任何其他路径 | nginx 风格 404 |
| 🌐 同上 | POST 任意路径（开启 `decoy-block-post` 后） | nginx 风格 500 |
| 🔑 OpenConnect / AnyConnect 等 VPN 客户端 | 登录、建立隧道 | 与原版一致，正常使用 |
| 🗝️ 带 camouflage 密钥的请求 | 任意 | 走正常流程 |
| 🚫 开启 camouflage 但没带密钥 | 任意 | 401（配了 `camouflage_realm`）或 404 |

---

## 交付文件

```
*-decoy.tar.xz     已打好补丁的完整源码
*-decoy.patch      相对官方源码的补丁（patch -p1）
modified-src/      只含被修改的文件，便于审阅
```

补丁针对的是配套的那一份官方 ocserv 源码，已在全新解压的官方源码上验证：`patch -p1` 能干净打上，结果与测试过的源码树一致。

<details>
<summary><b>被修改的文件</b>（点击展开）</summary>

| 文件 | 说明 |
|---|---|
| `src/worker-http-handlers.c` | 伪装页、nginx 风格错误页（404/401/500）、POST 路径白名单、非客户端请求日志 |
| `src/worker-vpn.c` | GET/POST 分发处接入伪装和拦截 |
| `src/worker.h` | 新增函数声明 |
| `src/log.c`、`src/log.h` | 文件日志、零点归档、保留天数清理 |
| `src/main.c` | 日志初始化；每天本地零点触发归档的定时器 |
| `src/worker.c` | worker 端日志初始化 |
| `src/config.c` | 解析新增的配置项 |
| `src/vpn.h` | 配置结构体新增字段 |
| `doc/sample.config` | 新增选项的说明 |
| `tests/test-owasp-headers` | 让该测试显式开启 `decoy-http-headers`（见配置项） |

</details>

---

## 快速开始

1. 编译并安装（见[编译与部署](#编译与部署)）。
2. 准备一个**自包含**的伪装页（样式、脚本、图片都内联进同一个 HTML 文件），放到 `/etc/ocserv/decoy/index.html`。
3. 在 `ocserv.conf` 里加上：

```ini
# 伪装页
decoy-server-header = "nginx"
decoy-page = /etc/ocserv/decoy/index.html
decoy-block-post = true

# 日志
log-level = 2
log-dir = /var/log/ocserv
log-retain-days = 30
```

4. 重启服务，并按[部署后自检](#部署后自检)验证。**务必用你自己的 VPN 客户端完整登录一次**，再切流量。

> [!TIP]
> 伪装页必须是**自包含的单文件**：除 `/` 和 `/index.html` 外，非 VPN 客户端访问的其他路径都是 404，所以页面不能再引用外部的样式、脚本或图片，需要的资源请用内联或 `data:` URI。

---

## 典型配置

按需要的强度选一个，都是在 `ocserv.conf` 里追加几行。

<details open>
<summary><b>① 只伪装首页和错误页</b></summary>

最小改动，POST 与原版一致。

```ini
decoy-server-header = "nginx"
decoy-page = /etc/ocserv/decoy/index.html
```

</details>

<details>
<summary><b>② 再收紧 POST</b></summary>

非 VPN 客户端的 POST 一律 500，VPN 客户端只能 POST 到 `/`、`/auth` 等允许的路径。

```ini
decoy-server-header = "nginx"
decoy-page = /etc/ocserv/decoy/index.html
decoy-block-post = true
```

</details>

<details>
<summary><b>③ 再加上文件日志</b></summary>

```ini
decoy-server-header = "nginx"
decoy-page = /etc/ocserv/decoy/index.html
decoy-block-post = true

log-level = 2
log-dir = /var/log/ocserv
log-retain-days = 30
```

</details>

<details>
<summary><b>④ 配合 camouflage（原有功能，客户端地址需要带密钥）</b></summary>

没带密钥的请求只会得到 401 或 404，**到不了伪装页**。客户端连接地址写成 `https://你的域名/?你的密钥`。

```ini
camouflage = true
camouflage_secret = "你的密钥"
# camouflage_realm = "Restricted Content"   # 不配则返回 404
```

</details>

---

## 配置项

全部写在 `ocserv.conf` 里，默认都是关闭或与原版一致。

| 选项 | 默认值 | 作用域 | 说明 |
|---|---|---|---|
| `decoy-server-header` | `"nginx"` | 虚拟主机 | 伪装页和错误页的 `Server` 头，同时是错误页页脚的名称。最长 128 字符，不能含控制字符，非法值启动时报错 |
| `decoy-page` | 未设置 | 虚拟主机 | 伪装页的 HTML 文件路径。每次请求都读取，改文件无需重启。未设置或文件读不了时显示内置占位页，并在日志里记一条 |
| `decoy-http-headers` | `false` | 虚拟主机 | 伪装页是否带上 `included-http-headers`。**默认不带**：其中的 `Content-Security-Policy: default-src 'none'` 会让浏览器拦截页面的内联样式、脚本和图片。404/401/500 页始终带 |
| `decoy-block-post` | `false` | 虚拟主机 | 开启后：非 VPN 客户端的 POST 一律返回 500；POST 只允许少数路径，其余返回 500。详见“行为说明” |
| `log-dir` | 未设置（关闭） | 全局，不可热重载 | 日志目录，必须是绝对路径。设置后，日志除 syslog/stderr 外也写入该目录 |
| `log-retain-days` | `0`（永不删除） | 全局，不可热重载 | 删除超过这个天数的归档文件，范围 0–36500。只有配了 `log-dir` 才有意义 |

说明：

- 命名的虚拟主机不会继承默认主机的 `decoy-*` 设置，需要在各自的配置段里单独写。
- 修改 `tests/test-owasp-headers` 的原因：该测试用 curl 访问 `/`，而 curl 会被当作非 VPN 客户端，伪装页默认不带 `included-http-headers`，所以测试里显式加了 `decoy-http-headers = true`。

---

## 行为说明

### 请求处理流程

```mermaid
flowchart TD
    A(["收到请求"]) --> B{"开启 camouflage<br/>且未带密钥？"}
    B -- 是 --> C["401（配了 realm）<br/>否则 404"]
    B -- 否 --> D{"已知 VPN 客户端 UA<br/>或已通过密钥校验？"}
    D -- 否 --> E{"请求方法"}
    E -- GET --> F{"路径是 / 或<br/>/index.html？"}
    F -- 是 --> G["伪装页"]
    F -- 否 --> H["404（nginx 风格）"]
    E -- POST --> I{"decoy-block-post<br/>已开启？"}
    I -- 是 --> J["500（nginx 风格）"]
    I -- 否 --> K["原流程<br/>日志记 decoy pass"]
    D -- 是 --> L{"POST 且已开启 decoy-block-post<br/>且路径不在允许列表？"}
    L -- 是 --> J
    L -- 否 --> M["原有流程：登录 / 隧道"]

    classDef ok fill:#d4edda,stroke:#28a745,color:#000
    classDef decoy fill:#e2e3e5,stroke:#6c757d,color:#000
    classDef deny fill:#f8d7da,stroke:#dc3545,color:#000
    class M,K ok
    class G,H decoy
    class C,J deny
```

### 谁算“VPN 客户端”

按请求的 `User-Agent` 判断：被识别为 OpenConnect、AnyConnect 等已知 VPN 客户端的，走原有流程，不受伪装影响。其他一律视为“非 VPN 客户端”，包括浏览器、curl、扫描器，以及**没有 UA 头**的请求。

已经证明知道 camouflage 密钥的请求（开启了 `camouflage` 且校验通过），不按“非客户端”处理，直接走正常流程。

### GET

| 请求（非 VPN 客户端） | 应答 |
|---|---|
| `/`、`/index.html` | 伪装页，`Server: nginx`，不含 `X-Transcend-Version`、`webvpncontext` cookie |
| 其他路径 | nginx 风格 404 |

这一行为没有开关，安装后即生效。VPN 客户端的 GET 不受影响。

### POST

默认（`decoy-block-post = false`）：行为与原版相同，任意 URL 的 POST 都会进入登录处理，返回 ocserv 的 XML。只是非客户端 UA 的 POST 会在日志里记一条 `decoy pass`。

开启 `decoy-block-post = true`：

| 请求 | 应答 |
|---|---|
| 非 VPN 客户端 UA，任何 URL | `500 Internal Server Error`（nginx 风格） |
| VPN 客户端 UA，POST `/`、`/auth`（可带 `?查询串`） | 正常登录流程 |
| VPN 客户端 UA，POST 其他路径 | `500` |

POST 允许的路径只有：

- `/` 和 `/auth`：客户端首次握手走 `/`，登录表单的提交地址是写死的 `/auth`（ocserv 原本如此，不可配置）。
- `/svc`：仅当开启了 `cisco-svc-client-compat`（Cisco IP 电话用）。
- 已配置的 `kkdcp` 路径（Kerberos 代理）。
- `/<组名>`：仅当开启了 `select-group-by-url`，且组名在 `select-group` 里列出，或是 `default-select-group`。注意开启 `cisco-client-compat` 时会自动开启 `select-group-by-url`（启动时会提示），官方示例配置里它默认就是开启的。

`/VPN`（旧别名）会被拦。

### 错误页

404、401、500 都是 nginx 风格的页面，带 `Server`、`Date`、`Content-Type` 头，并带上你配置的 `included-http-headers`。

camouflage 的拒绝响应（ocserv 原有功能）状态码和 `WWW-Authenticate` 头不变，只是页面外观换成了 nginx 风格。

### 与 camouflage 的关系

camouflage 的校验逻辑没有改动。开启 `camouflage = true` 后，没带密钥的请求先被 camouflage 拦下，返回 401（配了 `camouflage_realm`）或 404，**到不了伪装页**，也到不了 500。

### 不受影响的部分

积分和封禁机制（`ban-points-*`、`max-ban-score`）没有改动：补丁没有任何一行涉及它。注意 ocserv 对本机地址不执行封禁。

---

## 日志

### 非客户端请求的记录

在 `log-level >= 2`（info）时记录，客户端 IP 在日志前缀里：

```
2026-11-13 00:03:12 INFO   ocserv[27927]: worker: 203.0.113.7 decoy page: GET '/' UA 'Mozilla/5.0 ...'
2026-11-13 00:03:15 INFO   ocserv[27927]: worker: 203.0.113.7 decoy 404: GET '/admin' UA 'zgrab'
2026-11-13 00:03:20 INFO   ocserv[27927]: worker: 203.0.113.7 decoy 500: POST '/' UA 'curl'
2026-11-13 00:03:25 INFO   ocserv[27927]: worker: 203.0.113.7 decoy pass: POST '/' UA ''
```

| 标记 | 含义 |
|---|---|
| `decoy page` | GET 请求，返回了伪装页 |
| `decoy 404` | GET 请求，返回了 404 |
| `decoy 500` | POST 被拦（开启了 `decoy-block-post`） |
| `decoy pass` | 非客户端 UA 的 POST，按原流程处理（未开启 `decoy-block-post`） |

URL 和 UA 是客户端可控的内容，写入前只保留可打印的 ASCII（其他字符换成 `?`），URL 最多 160 字符，UA 最多 64 字符。**POST 的请求体不会被记录**，因为可能含密码。

公网扫描器很多，每个请求一行，日志量会明显增加。

### 文件日志（`log-dir`）

```
/var/log/ocserv/
├── ocserv.log                  当前日志，没有时间戳
├── ocserv-2026-11-13.log       归档，带日期
└── ocserv-2026-11-12.log
```

零点归档的过程：

```mermaid
sequenceDiagram
    autonumber
    participant M as 主进程
    participant D as 日志目录
    participant W as worker / sec-mod
    Note over M: 本地时间 00:00
    M->>D: 把 ocserv.log 改名为 ocserv-日期.log
    M->>D: 新建 ocserv.log
    M->>D: 写入一条 log file archived as ...
    W->>D: 写日志前检查：路径指向的文件还是我持有的那个吗？
    D-->>W: 不是，文件已经换了
    W->>D: 重新打开 ocserv.log，继续写
```

- **格式**：`YYYY-MM-DD HH:MM:SS 级别 ocserv[进程号]: 内容`，时间是服务器本地时间。每条记录一行，内容里的控制字符会被替换。
- **额外一路输出**：文件日志是在 syslog 和 stderr 之外增加的，原有输出不变。
- **每天零点归档**：本地时间零点，**主进程**把 `ocserv.log` 改名为 `ocserv-日期.log`（日期是这份内容所属的那一天，由进程自己记录，不看文件修改时间），再开新的 `ocserv.log`。同一天已有归档时加序号，如 `ocserv-2026-11-12.1.log`，不会覆盖。
- **所有进程自动跟上**：被沙箱限制的 worker 不能改名，所以所有进程每次写之前都检查路径指向的文件是否还是自己持有的那个，不是就重新打开 `ocserv.log`。手工 `mv` 或外部 logrotate 也因此能被各进程接上。
- **启动时的遗留文件**：如果发现 `ocserv.log` 里是更早日期的内容（比如零点时服务停着），会先按其修改日期归档，再继续写。
- **归档结果可见**：每次归档会在新日志里写一条记录。

```
INFO   ocserv[316]: log file archived as /var/log/ocserv/ocserv-2026-11-13.log
WARN   ocserv[316]: cannot archive the log file as .../ocserv-2026-11-13.log: Operation not permitted
```

  第二条表示系统拒绝了改名（例如文件被设了 `chattr +a`），当天内容会继续留在 `ocserv.log`，下一个零点再归档。
- **按天数清理**：`log-retain-days` 由主进程在启动和每次零点清理，识别 `ocserv-日期.log`、带序号的和 `.gz`，**不会删除当前的 `ocserv.log`**，也不会碰不匹配命名规则的文件。
- **目录权限**：目录不存在时会自动创建并交给 `run-as-user`；目录已存在时不会改它的属主，必须让 `run-as-user` 可写。
- **不内置压缩**：需要的话用 cron 对两天前的文件做 gzip，清理逻辑会连 `.gz` 一起处理。
- **`chroot-dir`**：配置了它时，worker 继续写启动时打开的文件（**未实测**）。

---

## 编译与部署

### 编译

用交付的完整源码包，或在对应的**官方**源码上打补丁：解压官方源码包，进入源码目录后执行：

```bash
patch -p1 < /path/to/the.patch
```

编译（沿用你原来的 `configure` 参数）：

```bash
./configure <原有参数>
make
make install DESTDIR=/tmp/stage
```

> [!NOTE]
> 如果要用 `isolate-workers = true`，编译机需要装 **`libseccomp-devel`**（开发包）。没装的话编译能成功，但启动时会报 `'isolate-workers' is set to true, but not compiled with seccomp or Linux namespaces support`。装好后重新 `configure` 并编译，用 `grep HAVE_LIBSECCOMP config.h` 确认。

### 部署到生产机

- **生产机只需要运行库，不需要 `-devel` 包**。例如 seccomp 只要 `libseccomp`。拷贝前后用 `ldd` 检查有没有 `not found`：

  ```bash
  ldd /你的安装路径/ocserv /你的安装路径/ocserv-worker | grep "not found"
  ```
- 编译机和生产机最好是同一个发行版、同一代系统，否则 glibc 不匹配时程序无法启动。
- **`ocserv` 和 `ocserv-worker` 必须放在同一个目录并且同时更新**。主进程是在自己路径后加 `-worker` 来启动 worker 的，worker 每次连接都从磁盘重新启动。
- 用 `DESTDIR` 暂存整个安装树再整体拷贝，保证路径布局正确。
- 配置文件、证书、`decoy-page` 指向的 HTML 要一起放好。伪装页应是**自包含的单文件**，因为其他路径对非客户端都是 404。

**部署清单**

- [ ] `ocserv` 和 `ocserv-worker` 在同一个目录，并且都已更新
- [ ] `ldd` 检查没有 `not found`
- [ ] 配置文件、证书、伪装页都已就位
- [ ] 日志目录存在，或 `run-as-user` 有权限创建
- [ ] 执行了 `systemctl restart ocserv`（不是 `reload`）
- [ ] 用 `strings` 确认主进程和 worker 都带有本项目的代码
- [ ] 用自己的 VPN 客户端完整登录一次

### systemd

源码包自带的服务文件的启动命令是 `ocserv --log-stderr --foreground --pid-file /run/ocserv.pid --config /etc/ocserv/ocserv.conf`，前台运行，日志同时进 journal 和 `log-dir`，两者互不影响。

> [!IMPORTANT]
> **替换二进制后必须 `systemctl restart ocserv`，不能只 `reload`**：`reload` 只发 HUP，不会重新加载程序文件，主进程仍是旧代码，而 worker 已经是新的，新旧混用会让日志行为不可预期。重启会断开现有连接。

确认运行的主进程和 worker 确实带有本项目的代码（二进制里有这条字符串）：

```bash
strings /proc/$(systemctl show -p MainPID --value ocserv)/exe | grep -c 'log file archived as'   # 应输出 1
strings /你的安装路径/ocserv-worker | grep -c 'log file archived as'                              # 应输出 1
```

---

## 部署后自检

```bash
H=https://你的域名

# 1. 浏览器 UA：应看到伪装页，Server: nginx，没有 X-Transcend-Version 和 webvpncontext
curl -skD - -A "Mozilla/5.0" $H/ | head -20

# 2. 其他路径：nginx 风格 404
curl -sk -o /dev/null -w '%{http_code}\n' -A "Mozilla/5.0" $H/auth

# 3. 开了 decoy-block-post 时：POST 应返回 500
curl -sk -o /dev/null -w '%{http_code}\n' -A "Mozilla/5.0" -X POST $H/

# 4. 伪装页不应带 CSP（decoy-http-headers 默认关）
curl -skI -A "Mozilla/5.0" $H/ | grep -i -E "content-security|clear-site"   # 应无输出

# 5. 日志
ls -l --time-style=full-iso /var/log/ocserv/
tail -F /var/log/ocserv/ocserv.log      # 用 -F：-f 在文件被改名后会一直盯着旧文件
```

零点之后在 `ocserv.log` 里搜 `archived as` 或 `cannot archive`，可以直接确认归档结果。

---

## 常见问题

<details>
<summary><b>伪装页的样式或图片显示不全</b></summary>

多半是响应头里带了 `Content-Security-Policy: default-src 'none'`，浏览器会据此拦截页面的内联样式、脚本和图片。`decoy-http-headers` 默认是 `false`，伪装页不会带这些头，先确认没有被打开：

```bash
curl -skI -A "Mozilla/5.0" https://你的域名/ | grep -i -E "content-security|clear-site"   # 应无输出
```

另外页面本身必须是自包含的单文件，见[快速开始](#快速开始)里的提示。

</details>

<details>
<summary><b>VPN 客户端登录时收到 500</b></summary>

只有开启了 `decoy-block-post` 才会出现，常见原因：

- 客户端的 `User-Agent` 没有被识别为 VPN 客户端；
- 客户端 POST 的路径不在允许列表里，例如旧别名 `/VPN`，或用 `/组名` 登录但组名没有写进 `select-group`。

处理办法：把组名加进 `select-group`，或者先去掉 `decoy-block-post = true` 再排查。

</details>

<details>
<summary><b>日志没有在零点归档</b></summary>

按顺序检查：

1. 确认替换二进制后做的是 `systemctl restart ocserv`，不是 `reload`，并用[systemd](#systemd)里的 `strings` 命令确认主进程带有本项目的代码。
2. 零点之后在 `ocserv.log` 里搜 `archived as` 或 `cannot archive`，直接就能看到归档结果和失败原因。
3. 用 `lsattr /var/log/ocserv/ocserv.log` 看文件有没有 `a` 或 `i` 属性，这两个属性会让系统拒绝改名。
4. 看日志用 `tail -F`，而不是 `tail -f`：后者在文件被改名后会一直盯着旧文件。
5. 同一天已经有归档时，新的归档会加序号，例如 `ocserv-2026-11-12.1.log`，这是正常的。

</details>

<details>
<summary><b>启动时报 isolate-workers 相关的错误</b></summary>

报错内容是 `'isolate-workers' is set to true, but not compiled with seccomp or Linux namespaces support`，说明编译时没有检测到 `libseccomp`。两种处理办法：

- 在编译机上装 `libseccomp-devel`，重新 `configure` 并编译（推荐，保留 worker 的沙箱隔离）；
- 或者在配置里设 `isolate-workers = false`，不用重新编译，但 worker 少了一层沙箱。

</details>

<details>
<summary><b>能修改登录用的 /auth 路径吗</b></summary>

不能。`/auth` 是 ocserv 原本写死的，既在服务器的路径表里，也在登录表单的提交地址里，没有任何配置项可以改。

</details>

---

## 回滚

- 只想去掉某个功能：删掉对应配置行后 `systemctl restart ocserv`。`decoy-block-post`、`log-dir`、`decoy-page` 等都是可选的。GET 的伪装没有开关，要去掉就需要换回原版。
- 回到原版：换回原版的 `ocserv` 和 `ocserv-worker`，**两个一起换**，然后重启。
- 日志目录里已生成的 `ocserv.log` 和归档文件可以保留或自行清理，原版不会读取它们。

---

## 许可证

与上游 ocserv 相同的开源许可证（GPL），详见源码包里的 `COPYING`。本项目是对 ocserv 的修改，随源码一起按该许可证发布。
