# 智能门禁 · 自助升级操作手册

> 适用：固件 V3.9.1 及以上 / App v1.3.1 及以上
> 目标：**不依赖任何人**，自己就能发布新固件、升级设备和 App。
>
> ⚠️ **V3.9.1 安全升级注意（必读）**：V3.9.1 起所有开门/指纹/OTA 指令都必须带 HMAC 签名，
> 旧版 App（v1.2.7 及以前）发出的明文 `on` 指令会被拒绝。推荐升级顺序：
> 1. 先配置 Secret `CMD_MASTER_KEY`（64 位十六进制随机串）并发布 **App v1.3.1**，让手机先升级；
> 2. 再发布 **固件 V3.9.1**，然后在 App 设置页给设备升级。
> **兼容说明**：App v1.3.1 会自动识别设备固件——设备还是 V3.8.x 时自动使用旧版明文协议（功能不受影响），
> 设备升级到 V3.9.1 后自动切换为 V2 签名协议。因此手机先升级 App 不会失去对旧设备的控制。
> 若之前装过过渡版 App v1.3.0 或设备已升到过渡版 V3.9.0（当时用公开默认密钥编译）：App v1.3.1 会自动识别 V3.9.0 并用默认密钥签名，把它 OTA 到 V3.9.1；重启后自动切回 Secret 密钥，无需 USB。
> 但旧 App v1.2.7 及以前不认识签名协议，设备升到 V3.9.1 后它无法开门/管理，请务必让手机先升级 App。
> 若暂时还有旧手机没升级，可把 `firmware/main/app_config.h` 的 `APP_ALLOW_LEGACY_CMDS` 保持为 `1`（兼容仅带密码校验的旧指令，明文开门/指纹写入/OTA 仍然拒绝）；全部升级后改成 `0`。

---

## 一、这套自助升级是怎么工作的（看一遍就懂）

```
你改代码 → push 到 GitHub → GitHub Actions 云端自动编译 → 固件/App 自动发布
                                                          ↓
                                            设备和 App 从 jsDelivr CDN 拉取
```

- **固件托管**：本 GitHub 仓库（公开）。`firmware.bin` 和 `version.json` 放在仓库根目录。
- **App 托管**：同一个仓库。`smartdoor-latest.apk` 和 `app_version.json` 也在根目录。
- **下载通道**：jsDelivr CDN，国内能访问，地址固定不变：
  - 固件：`https://cdn.jsdelivr.net/gh/3393931673/smart-door@release/firmware.bin`
  - 版本清单：`https://cdn.jsdelivr.net/gh/3393931673/smart-door@release/version.json`
  - App：`https://cdn.jsdelivr.net/gh/3393931673/smart-door@release/smartdoor-latest.apk`
  - App 清单：`https://cdn.jsdelivr.net/gh/3393931673/smart-door@release/app_version.json`

设备和 App 里的下载地址已经写死成上面这些（固件里 `app_config.h` 的 `APP_OTA_FIRMWARE_URL`，App 里 `index.html` 的 `OTA_BASE_URL`）。**以后你不用改地址，只要往仓库里放新文件就行。**

---

## 二、一次性准备（只做一次，约 15 分钟）

### 1. 注册 GitHub 账号

去 https://github.com 注册（用邮箱）。记住你的**用户名**（GitHub 个人主页地址 `https://github.com/你的用户名` 里的那段）。

### 2. 创建仓库

1. 登录后点右上角 `+` → `New repository`。
2. Repository name 填：`smart-door`
3. 选 **Public**（公开，jsDelivr 才能访问）。
4. 勾选 `Add a README file`（随便，后面会覆盖）。
5. 点 `Create repository`。

### 3. 把代码推到仓库

把 `smartdoor-release` 这个文件夹里的所有内容推到你刚建的仓库。两种方式任选：

**方式 A（网页上传，最简单）：**
1. 打开你的仓库页面，点 `Add file` → `Upload files`。
2. 把 `smartdoor-release` 文件夹里的**所有文件和文件夹**拖进去（包括隐藏的 `.github` 文件夹——如果看不到隐藏文件，先在文件管理器里开启显示隐藏文件）。
3. 底部点 `Commit changes`。

**方式 B（命令行，如果你会 git）：**
```bash
cd smartdoor-release
git init
git add .
git commit -m "init: 智能门禁自助升级仓库"
git branch -M main
git remote add origin https://github.com/3393931673/smart-door.git
git push -u origin main
```

### 4. 配置 Secrets（密钥，重要！）

仓库里的代码不含你的 WiFi 密码和签名密钥，这些通过 GitHub Secrets 注入，编译时才用。

进入仓库 → `Settings` → 左侧 `Secrets and variables` → `Actions` → `New repository secret`，逐个添加下面 **7 个**：

| Secret 名字 | 值 | 从哪来 |
|---|---|---|
| `WIFI_SSID` | 你家 WiFi 名称 | 例如 `MyHomeWiFi_2.4G` |
| `WIFI_PASSWORD` | 你家 WiFi 密码 | 路由器背面 / 你设的 |
| `BEMFA_CLIENT_ID` | 巴法云私钥 | 巴法云控制台 → 你的头像 → 私钥 |
| `CMD_MASTER_KEY` | 指令签名主密钥（64 位十六进制） | 自己生成：`openssl rand -hex 32`（**固件和 App 共用同一个值**） |
| `KEYSTORE_JKS_BASE64` | 签名密钥的 base64 文本 | 见下方说明 |
| `KEYSTORE_STORE_PASSWORD` | 签名库密码 | 见下方说明 |
| `KEYSTORE_KEY_PASSWORD` | 签名密钥密码 | 见下方说明 |

**关于 `CMD_MASTER_KEY`：**
- 固件编译时写入 `app_secrets.h`（`APP_CMD_MASTER_KEY`），App 编译时注入 `door_app/index.html`（`CMD_MASTER_KEY_BUILT`）；两边必须**完全一致**，否则 App 发出的签名指令会被设备拒绝（所有敏感操作失效）。
- 如果不配置，两个工作流都会回退到 `app_config.h` 里的公开默认值（只适合调试，**量产必须配置随机值**）。
- 更换这个值等于作废所有已安装旧 App 的签名，需要同时重新发布固件和 App。

**KEYSTORE_JKS_BASE64 / 两个密码从哪来：**
- 当初 AI 帮你生成签名密钥时，密码是固定的。向帮你部署的人要这两个值；或者如果你手里有 `family-door-release.jks` 文件和密码，自己用 `base64 -w0 family-door-release.jks` 生成 base64。
- `KEYSTORE_STORE_PASSWORD` 和 `KEYSTORE_KEY_PASSWORD` 通常是同一个值（当前密钥它们相同）。
- ⚠️ 这些值是敏感信息，**不要发给别人、不要贴公开地方**。只填在 GitHub Secrets 里。

### 5. 触发首次编译

推完代码后，Actions 会自动开始编译（因为 `.github/workflows/` 里有工作流）。

看进度：仓库页面顶部 `Actions` 标签 → 能看到 `编译并发布固件` 和 `编译并发布 App` 两个任务在跑。

- 绿色对勾 = 成功，产物已自动提交到仓库根目录。
- 红色叉 = 失败，点进去看日志，对照本文「故障排查」。

首次编译成功后，`release` 分支上会出现 `firmware.bin`（固件），`smartdoor-latest.apk` 会更新为最新 App 版本。

---

## 三、以后怎么发新固件（日常，3 步）

> 前提：你已经装好了 **App v1.3.1**、设备已经升到 **V3.9.1**（这两个的地址都已指向 `release` 分支），并且 GitHub Secret 里已配置好 `CMD_MASTER_KEY`。

### 步骤

1. **改代码**：在 GitHub 网页打开 `firmware/` 里要改的文件，点铅笔图标编辑，改完 `Commit changes`（直接提交到 main）。
   - 或者本地改好，`git push` 到 main。
2. **改版本号**：版本号散落在 **4 个文件**，必须四处改成同一个值并保持一致（否则会出现「App 显示有新版、但升级后版本没变」的坑）：
   - `firmware/main/app_config.h` → `APP_DIAG_FW_VERSION`（**这个决定 `version.json` 标什么版本**，工作流从这里读取）
   - `firmware/main/app_servo.c` → `APP_FW_VERSION`（决定 App 里显示的设备固件版本）
   - `firmware/main/main.c` → `FIRMWARE_VERSION`（决定设备开机横幅打印的版本）
   - `firmware/components/diag_log/diag_upload.c` → `#ifndef APP_DIAG_FW_VERSION` 下面的默认值（远程诊断日志里显示的版本）
   - 四处都从 `V3.9.1` 改成 `V3.9.1`，分别提交（或一次性提交）。
   - ⚠️ 版本号必须比设备当前版本大，否则 App 不提示升级。
   - ✅ 不用担心漏改：编译时工作流会扫描整个固件，只要有任意一处版本号不一致就直接报红（提示"固件内存在与版本号不一致的字符串"）。
3. **等编译**：去 `Actions` 看 `编译并发布固件`，等它变绿（约 3~5 分钟）。

完成后，仓库根目录的 `firmware.bin` 和 `version.json` 已自动更新（`version.json` 里带 `sha256`，设备下载后强制校验），jsDelivr 缓存也已自动刷新。

### 让设备升级

- App 里：`设置 → 固件升级 → 检查更新 → 立即升级`（升级需要当前已验证设置密码；App 会等设备回执并显示进度/失败原因）。
- 巴法云控制台手动发指令已改为签名协议，不再能用明文 `OTA_START` 触发，请统一用 App 升级。

> 发版后建议等 1~2 分钟再让设备升级（给 jsDelivr 缓存全球生效留时间）。
> V3.9.1 起启用了新固件健康确认与自动回滚：新固件首次启动后 180 秒内若仍连不上 Wi-Fi，会自动回滚到旧固件重启，避免升级变砖。

---

## 四、以后怎么发新版 App（日常，4 步）

1. **改代码**：App 的网页在 `app/` 目录，`app/index.html` 是主页面；安卓原生部分在 `app/android/`。
   - 实际打进 APK 的是 `door_app/` 目录（Capacitor 的 `webDir` 指向它），所以**改完 `app/index.html` 必须同步一份到 `door_app/index.html`**；`sw.js`、`manifest.webmanifest` 同理。
   - 最简单的一条命令：`cp app/index.html door_app/index.html && cp app/sw.js door_app/sw.js && cp app/manifest.webmanifest door_app/manifest.webmanifest`
2. **改版本号**（三处，保持一致）：
   - `app/index.html` 里的 `const APP_VERSION = '1.3.1'` → 新版本号（同时同步到 `door_app/index.html`）
   - `app/android/app/build.gradle` 里 `versionCode` +1（如 20→21）、`versionName` 改成新版本号
   - 改了页面资源时把 `sw.js` 里的 `CACHE = 'door-v21'` 版本号 +1（`app/sw.js` 与 `door_app/sw.js` 两份同步），避免 PWA 缓存旧页面
   - ✅ 漏改也发不出去：工作流会先比对 `versionName`、`app/index.html`、`door_app/index.html` 三者的版本号，并且检查 `sw.js`、`manifest.webmanifest` 两份是否一致，不一致直接报红。
   - 工作流在打包前会把 `CMD_MASTER_KEY` 注入到构建用的 `door_app/index.html`（占位符 `__CMD_MASTER_KEY__` 仅在 CI 内存中替换，不提交回仓库）。
3. **提交**到 main。
4. **等编译**：`Actions` → `编译并发布 App` 变绿（约 5~8 分钟）。

完成后，根目录 `smartdoor-latest.apk` 和 `app_version.json` 自动更新。已装 App 的用户打开 App 会自动弹窗提示更新；如果没弹，进 `设置` 页点「检查 App 更新」也能拉到。

---

## 五、地址清单（记下来，备用）

| 用途 | 地址 |
|---|---|
| 固件下载（设备拉） | `https://cdn.jsdelivr.net/gh/3393931673/smart-door@release/firmware.bin` |
| 固件版本清单（App 判断） | `https://cdn.jsdelivr.net/gh/3393931673/smart-door@release/version.json` |
| App 下载 | `https://cdn.jsdelivr.net/gh/3393931673/smart-door@release/smartdoor-latest.apk` |
| App 版本清单 | `https://cdn.jsdelivr.net/gh/3393931673/smart-door@release/app_version.json` |
| 仓库首页 | `https://github.com/3393931673/smart-door` |
| Actions 编译进度 | `https://github.com/3393931673/smart-door/actions` |

浏览器直接打开上面的地址，能下载/看到内容 = 正常。

> **关于 `@release`**：地址里的 `@release` 表示从仓库的 `release` 分支读取（不是 `main`）。工作流编译完成后会把 `firmware.bin`、`version.json`、`smartdoor-latest.apk`、`app_version.json` 提交到 `main`，再强制更新 `release` 分支指向最新产物，先等 GitHub raw 的清单刷新，再调用 jsDelivr 的 purge 接口清缓存，这样新文件能尽快生效。你平时只需要往 `main` 提交代码，发布这一步是自动的。
>
> ⚠️ **不要改回 git tag（标签）发布**：jsDelivr 对 tag 的“标签→提交”解析结果和标签归档缓存极长，移动同名 tag 即使删除重建 + purge，仍可能长期返回旧版本文件。统一使用长期存在的 `release` 分支即可。

---

## 六、故障排查

| 现象 | 原因 | 处理 |
|---|---|---|
| Actions 编译失败，日志提示缺少 Secrets | 没配全 Secret | 回「二.4」补全（含 `CMD_MASTER_KEY`） |
| App 提示“等待 60 秒仍未收到回复”/指令无反应 | 固件和 App 的 `CMD_MASTER_KEY` 不一致，或 App 还是旧版 v1.2.7 | 确认两边使用同一个 Secret 后分别重新发布 App 和固件 |
| App 提示“密码连续错误次数过多，已锁定” | 固件输错密码 5 次触发保护 | 等 60 秒后重试；忘记密码可用 USB 直刷并擦除 NVS |
| 升级 App 后旧设备（V3.8.x）仍能操作吗 | App v1.3.1 自动识别旧固件并切到兼容模式 | 能正常开门/管理；在 App 设置页升级固件到 V3.9.1 后自动改用签名协议 |
| 旧 App v1.2.7 在设备升级后没反应 | 旧 App 不会发 V2 签名，危险指令被新固件拒绝 | 先把手机 App 升级到 v1.3.1 |
| Actions 固件编译失败 | 代码有语法错 | 看日志具体哪行，修代码 |
| 编译成功但设备拉不到固件 | jsDelivr 缓存没刷新 / 仓库不是 Public | 确认仓库 Public；Actions 手动运行「刷新 CDN 缓存」工作流（单路径 1 小时只能 purge 一次，不要连续触发）；仍不行看最后一步日志的 SHA-256 |
| App 不提示新固件 | `version.json` 的 version 没比设备大 | 改大版本号重新发 |
| App 没弹更新提示 | 更新检查只在打开 App 时做一次，可能被其它弹窗挡住 | 进 `设置` 页点「检查 App 更新」，或彻底关掉 App 重开 |
| App 界面还是旧的 | 浏览器/PWA 缓存了旧网页 | 新版已改成"页面走网络优先"；若仍旧，关掉 App 重开或清缓存 |
| 设备升级失败（`SHA_MISMATCH`） | 下载到的固件与清单 sha256 不一致（缓存旧文件/传输损坏） | 等 CDN 刷新后重试；确认 `version.json` 的 `sha256` 与 `firmware.bin` 一致（CI 会自动计算） |
| 新固件升级后连不上 | 新固件 180 秒内未联网会自动回滚旧固件重启 | 检查 WiFi/路由器；若已回滚，用 USB 直刷恢复 |
| 想回滚旧版本 | 不想用 OTA 降级 | 用 USB 连电脑 `idf.py flash` 烧旧 bin（最稳） |
| jsDelivr 国内偶尔抽风 | CDN 节点问题 | 等几分钟重试；长期可考虑换阿里云 OSS 托管 |

---

## 七、安全提醒

- `WIFI_PASSWORD`、`BEMFA_CLIENT_ID`、`CMD_MASTER_KEY`、签名密钥密码**只填在 GitHub Secrets**，不要写进代码、不要发聊天。
- 设备与巴法云之间已改为 **MQTT over TLS（mqtts://bemfa.com:9503，内置根证书校验）**，链路中不再明文传输私钥和指令。
- 所有敏感指令（开门、指纹增删/列表/录入、改参数/改密、OTA、诊断日志、webhook）都走 **V2 签名协议**（HMAC-SHA256 + 随机 nonce 防重放，nonce 记录持久化到 NVS）；设置密码采用常量时间比较，连续输错 5 次锁定 60 秒。
- 说明：App 内置的签名密钥属于“设备级共享密钥”，能防网络上的陌生人和明文协议伪造，但无法防止逆向 APK 提取。要真正做到消费级一机一密，还需要设备配网绑定（SoftAP/BLE 配网 + 每设备独立密钥 + 云端账号体系），这是后续演进方向。
- 仓库是**公开**的，所以 `firmware/main/app_secrets.h` 已加入 `.gitignore`，不会被提交。本地编译时才需要它（复制 `app_secrets.h.example` 填写）。
- 签名密钥 `family-door-release.jks` 妥善备份。丢了以后 App 无法覆盖安装（用户得卸载重装）。
- 别给仓库开公开的 Issues/评论区无关权限，保持最小权限。
- 设置页的**出厂密码**写在公开代码里（`firmware/main/app_config.h` 的 `APP_DEFAULT_CFG_PASSWORD`）。装好 App 后请第一时间去 `设置 → 修改设置密码` 换成自己的密码，不要把出厂密码当长期密码用。
- OTA 已开启**自动回滚**（`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`）：新固件首次启动为“待确认”，联网成功后由固件自动确认有效；180 秒内连不上 Wi-Fi 会自动回滚旧固件并重启。即便如此，发固件前仍建议先在 App 里确认设备在线、并在固件下载地址能正常访问时升级。
- 固件已启用任务看门狗（Task WDT，10 秒超时 panic 复位），任务卡死会自动重启；Wi-Fi 断线采用 2s→60s 指数退避重连，离线启动不再卡死（本地指纹仍可用）。

---

## 八、完全离线兜底：USB 直刷

如果哪天 GitHub / jsDelivr 都用不了，或者设备 OTA 变砖，用最原始的方法：

1. 电脑装 ESP-IDF（乐鑫官网有一键安装器）。
2. 把 `firmware/` 源码放电脑，`firmware/main/` 下建 `app_secrets.h` 填好 WiFi 和私钥（复制 `app_secrets.h.example`）。
3. 数据线连 ESP32-C3：
   ```bash
   cd firmware
   idf.py set-target esp32c3
   idf.py build
   idf.py flash monitor
   ```
4. 烧录完成设备自动重启，运行新固件。

这个方法不依赖任何服务器，永远可用。
