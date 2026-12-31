# RFC 261230-03：统一的浏览器 Context 选项与持久化存储

- 状态：已实现受管目录模式，Linux、Windows 和 macOS arm64 的 slim 持久化专项已通过
- 日期：2026-12-30
- 来源：[Issue #5](https://github.com/ikey4u/zebkit/issues/5)（macOS 集成方提出，并表示愿意参与实测）
- 参考：[zebkit.h](../../src/engine/include/zebkit/zebkit.h)、[window.h](../../src/engine/include/zebkit/window.h)、[profile.cc](../../src/engine/profile.cc)、[view.cc](../../src/engine/view.cc)、[cookies.cc](../../src/engine/cookies.cc)、[cookie_key_file.cc](../../src/engine/cookie_key_file.cc)、[client_defaults.cc](../../src/engine/client_defaults.cc)、[API.md](../API.md)

本次改动前，zebkit 只有两类浏览器上下文：默认 Profile 可以通过 `--user-data-dir` 落盘，但整个引擎进程只有一份；`zebkit_context_new()` 可以按需创建彼此隔离的上下文，却固定走 `off_the_record = true`，进程退出后所有状态随之清空。多账号桌面应用需要的是两者之间的能力——同一进程内跑多套隔离上下文，且各自的数据在重启后可以恢复。

现在可以用 `zebkit_context_new_with_options()` 选择临时或持久化存储。创建 Context 后，用 `zebkit_view_new_in(ctx, ...)` 在里面打开页面。直接调用 `zebkit_view_new(...)` 仍使用默认 Profile。见 [API 用法](../API.md#independent-browser-contexts) 和[双账号示例](../../examples/persistent_context.py)。

---

## 1. 背景与范围

以一个同时登录两个账号的桌面应用为例：账号 A 打开的多个窗口需要共享登录态和站点数据，账号 B 的窗口不能读到 A 的任何数据；应用正常退出后，下次用相同的用户数据目录启动，两个账号各自的状态仍能恢复。

| 创建方式 | 数据共享范围 | 正常重启后 |
| --- | --- | --- |
| `zebkit_view_new(...)` | 默认 Profile 下的全部页面 | 使用同一持久化 `--user-data-dir` 时可恢复 |
| `zebkit_context_new()` 或 `zebkit_context_new_with_options("{}", &error)` | 该 Context 下的页面 | 仅存内存，退出后清空 |
| `zebkit_context_new_with_options("{\"storage\":{\"mode\":\"persistent\",\"name\":\"account-a\"}}", &error)` | 该 Context 下的页面 | 同一根目录、同名子目录且加密密钥一致时可恢复 |

首版明确验收三类站点数据：持久 Cookie、`localStorage` 与 `IndexedDB`。会话 Cookie 和 `sessionStorage` 遵循标准浏览器语义，不跨重启保留；窗口状态、JS 堆和运行期临时授权不在保存范围内。HTTP 缓存与 Service Worker 沿用 Chromium 原有落盘机制，首版不单独承诺离线应用状态恢复。

---

## 2. 统一接口与目录模型

### 2.1 为什么用统一选项入口 + 受管名称

主流桌面浏览器嵌入引擎在多 Profile 持久化上已经收敛到同一套思路：

- **单一构造入口承载配置**：CEF 通过 `CefRequestContext::CreateContext(settings)` 统一创建内存或落盘上下文；zebkit 自身也已在启动和窗口层建立了 `zebkit_init_with_settings()`（[zebkit.h](../../src/engine/include/zebkit/zebkit.h)）和 `zebkit_view_new_with_options()`（[window.h](../../src/engine/include/zebkit/window.h)）的 JSON 选项模式。用同一个入口创建 Context，后续如果要支持单上下文 `proxy`、`userAgent`、`cookies.thirdParty` 等选项，只需往 JSON schema 加键，不用再膨胀 C ABI。
- **引擎在单一根目录下托管子目录**：Microsoft WebView2（同为 Chromium 多 Profile 架构）通过单一 `userDataFolder` 搭配逻辑 `ProfileName` 管理多账号，Apple WKWebView 则通过 `WKWebsiteDataStore(forIdentifier:)` 由引擎托管目录布局。把持久化上下文收口在 `--user-data-dir` 之下，而不是默认放开任意外部路径，可以直接贴合 Chromium 单根沙箱和共享密钥机制。

### 2.2 C API 与各语言绑定

保留 `zebkit_context_new()`、`zebkit_view_new_in()` 和 `zebkit_context_close()` 不变（`zebkit_context_new()` 等价于传 `NULL` 或 `"{}"`），新增统一构造函数，错误返回沿用 [zebkit.h](../../src/engine/include/zebkit/zebkit.h) 的 `char **error` 约定（调用方用 `zebkit_free()` 释放，不需要时传 `NULL`）：

```c
ZEBKIT_API zebkit_context *zebkit_context_new_with_options(
    const char *options_json, char **error);
```

典型调用方式：

```c
/* 在引擎线程上调用；由宿主持有 ctx，直至不再需要该账号上下文。 */
char *error = NULL;
zebkit_context *ctx = zebkit_context_new_with_options(
    "{\"storage\":{\"mode\":\"persistent\",\"name\":\"account-a\"}}",
    &error);
if (!ctx) {
    /* 报告 error 并用 zebkit_free(error) 释放，不要把 NULL 传给 zebkit_view_new_in() */
    zebkit_free(error);
    return;
}

zebkit_view *view = zebkit_view_new_in(ctx, "https://example.com", 1024, 768);
if (!view) {
    zebkit_context_close(ctx);
    return;
}
/* 同一账号的后续窗口复用同一个 ctx；不再使用时调用 zebkit_context_close(ctx)。 */
```

各语言绑定与现有的 `View` 选项接口保持对称：

| 语言 | 统一入口 | 兼容性 |
| --- | --- | --- |
| C | `zebkit_context_new_with_options(options_json, &error)` | 保留 `zebkit_context_new()` |
| Rust | `Context::new_with_options(options_json)` | 保留 `Context::new()`，与 `View::new_with_options` 对齐 |
| Go | `NewContextWithOptions(options)` | 保留 `NewContext()`，与 `NewViewWithOptions` 对齐 |
| Python | `Context(options=None)` | 无参保持内存临时上下文 |
| 宿主 JS | `new zebkit.Context(options)` | 无参保持内存临时上下文 |

`zebkit_view_new_in(NULL, ...)` 会打开在默认 Profile 中。各绑定层必须把创建失败映射为错误或异常，不能把空句柄静默回退到默认 Profile。

### 2.3 JSON 选项结构（v1）

与 `zebkit_init_with_settings()`、`zebkit_view_new_with_options()` 一致：JSON 在做任何文件 I/O 之前整体验证，未知键、类型错误或非法组合直接拒绝并返回诊断信息。

```json
{
  "storage": {
    "mode": "persistent",
    "name": "account-a"
  }
}
```

首版仅定义 `storage` 对象（省略或传入 `NULL` / `{}` 等价于 `{"storage":{"mode":"memory"}}`）：

- `storage.mode`：`"memory"`（默认，内存临时上下文）或 `"persistent"`（磁盘持久化上下文）。
- `storage.name`：`mode` 为 `"persistent"` 时必填，为 `"memory"` 时禁止传入。要求宿主传入内部账号标识（不直接拿邮箱、令牌或网页输入拼路径），限定为 1 到 64 个字符的小写 ASCII 字母、数字、`-` 或 `_`，并拒绝 Windows 保留设备名、空串、路径分隔符、`..`、符号链接以及重解析点逃逸。

将来若按需开放任意绝对路径或单上下文覆盖项，直接在同一对象下自然扩展，不破坏既有接口：

- 外部路径（如确认需要）：在 `storage` 下增加与 `name` 互斥的 `directory`（绝对路径）；
- 单上下文网络/标识覆盖：在顶层并列复用 `startup_settings` 的既有键名（如 `proxy`、`userAgent`、`cookies`）。

### 2.4 磁盘布局与沙箱边界

宿主继续通过 `--user-data-dir`（或启动配置 `profileDirectory`）决定根目录，受管持久化上下文统一落在 `<user-data-dir>/Contexts/<name>/` 下（根目录本身照常支持中文等 Unicode 路径）：

```text
<user-data-dir>/
    Network/                    默认 Profile
    Contexts/
        account-a/
            Network/
            Local Storage/
            IndexedDB/
        account-b/
            ...
```

把目录收口在 `<user-data-dir>` 内部，直接复用两项现有保护：

- [client_defaults.cc](../../src/engine/client_defaults.cc) 中的 `GetSandboxedStorageServiceDataDirectory()` 返回默认 Profile 根目录，[profile.cc](../../src/engine/profile.cc) 在 Windows 上也将 `kUserDataPath` 加入 `SetExtraNoExecuteAllowedPath`。子目录天然处于已有沙箱授权范围内，不需要为每个账号放宽沙箱规则。
- [cookie_key_file.cc](../../src/engine/cookie_key_file.cc) 中的 `HasCookies()` 会递归扫描 `<user-data-dir>`（上限 64 层）检测已有 `Cookies.host`，避免密钥丢失后静默生成新密钥导致旧库无法解密。子目录落在根目录下就能自动受这套检查保护。

已有子目录须校验目录所有权标记，避免接管无关目录；若引擎启动时未指定持久化根目录而回退到了临时目录（[profile.cc](../../src/engine/profile.cc) 中的 `TemporaryUserData()`），`mode: "persistent"` 直接拒绝并返回错误。

**待与 Issue #5 提交者确认**：对方原文提到希望传入文件夹，目前还不确定 `storage.name` 受管子目录是否已满足其应用架构。若业务确实需要把不同 Context 放到 `<user-data-dir>` 之外的绝对路径，须先在三个桌面平台验证外部目录的沙箱授权、跨目录密钥丢失检测和路径冲突规则，再决定是否放开 `storage.directory`；绝不通过关闭沙箱或放开整个用户主目录来绕过限制。

---

## 3. 引擎实现要点

### 3.1 为 Profile 传入独立路径

[view.cc](../../src/engine/view.cc) 中的无参构造等价于传入空选项。[Profile::OpenContext](../../src/engine/profile.cc) 在文件操作前解析并校验选项。持久化模式检查用户目录和密钥提供器，校验受管目录里的 `.zebkit-context-v1` 标记并独占该文件。构造 Profile 时先确定独立路径，再创建 SimpleFactoryKey 和各项服务。进程全局的 `kUserDataPath` 保持不变。

### 3.2 沙箱存储路径与 Cookie 加密

[client_defaults.cc](../../src/engine/client_defaults.cc) 中的 `GetSandboxedStorageServiceDataDirectory()` 返回默认 Profile 根目录。Linux、Windows 和 macOS 均已在默认沙箱配置下验证持久化数据的重启恢复。Windows 的渲染器运行在不受信任的完整性级别，网络服务沿用 Chromium 默认设置，详见 [WINDOWS.md](../WINDOWS.md)。

Cookie 加密方面，[cookies.cc](../../src/engine/cookies.cc) 中的 `ConfigurePersistentCookies()` 按 `context->GetPath().Append(partition).AppendASCII("Network")` 定位数据库，加密密钥则由引擎统一管理（系统钥匙串、私有密钥文件、宿主传入密钥三种方式，见 [API.md](../API.md)）。持久化 Context 直接沿用引擎级密钥策略，不引入每账号独立密钥。

显式打开持久化 Context 时，引擎向 OSCrypt 请求加密器，检查它能否加密。macOS 为钥匙串授权预留 60 秒，其他平台等待 10 秒。密钥不可用或等待超时会返回 `unavailable:`。超时后仍可复用进行中的请求。系统明确返回失败后，解锁钥匙串再打开即可重新探测，无需删除账号数据。内存 Context 无需密钥，也不使用默认 Profile 的持久化 Origin Trials 存储。

构造函数同步返回。目录操作在线程池执行，等待期间引擎仍会处理任务。嵌套创建返回 `busy:`，嵌套调用 `zebkit_pump()` 返回 false。在 pump 的回调中同步创建也会延长该次 pump 的执行时间。等待期间收到退出请求，本次创建返回 `unavailable:`，随后处理退出。

### 3.3 目录独占与异步销毁

首次创建时，引擎在 `Contexts/.new-<UUID>/` 里锁定并写入归属标记，刷新成功后再将目录改为账号名。改名不会覆盖现有目录。Windows 目录继承用户数据根目录的权限，标记文件单独限制访问。改名前先关闭标记，改名后重新打开、加锁并验证。旧 POSIX 系统不支持排他改名时，在受管父目录上加锁并检查目标后再改名。应用应保持根目录私有。

创建中断留下的临时目录不占用账号名。新建账号时，引擎检查超过 24 小时的 `.new-<UUID>`，仅清理空目录或只含可独占的空标记、有效标记的目录。遇到其他文件就保留整个目录。已有账号目录缺少标记或标记不匹配时，返回 `invalid:`，保留原始数据供人工核查。

同一账号的多个窗口复用同一个 Context。POSIX 用 `flock`，Windows 用 `LockFileEx`。竞争者收到 `busy:`，其他文件系统或密钥错误返回 `unavailable:`。

调用 `zebkit_context_close()` 后，句柄立即失效。需要重开同一账号时，改用 `zebkit_context_close_async(ctx, done, data)`。返回 true 表示引擎已接收请求，释放目录锁后会在引擎线程调用一次 done。返回 false 时没有回调。宿主自管事件循环时应继续驱动它。Rust 和 Python 用 `close_async(done)`，Go 用 `CloseAsync(done)`，宿主 JS 用 `await ctx.closeAsync()`。

[view.cc](../../src/engine/view.cc) 根据窗口和渲染进程的销毁通知推进关闭。持久化 Profile 等待已加载分区的 Cookie 刷新、本地存储清理和 IndexedDB 关闭回调或服务断开，再销毁分区并释放目录锁。引擎正常退出时也会接管未关闭的 Context，合计等待最多 5 秒，超时记录错误并强制释放。

关闭通知只确认资源释放。应用应先等待写入完成，尤其是 IndexedDB 事务提交。Chromium 没有覆盖所有后台文件句柄的统一完成通知，服务断开、超时或进程崩溃时仍可能丢失未完成的写入。

### 3.4 关闭与清除分离

`zebkit_context_close()` 只负责关闭窗口、释放引擎资源并保留磁盘数据，不删除目录；退出登录由应用或网页按常规流程处理。目录迁移、自动清理、跨设备复制和 Cookie 导出均不纳入首版范围。CDP、Playwright 以及原有的无参 `zebkit_context_new()` 继续创建内存临时上下文，不向远程自动化接口暴露宿主本地路径。

---

## 4. 实现和验证范围

C、Rust、Go、Python 和宿主 JS 均已接入。Chromium M157 slim 在 Linux x64、Windows 11 x64（Build 26200，NTFS）和 macOS 27.3.1（arm64 虚拟机）上完成了持久化验证。[M160 升级](261230-02-chromium-roll.md) 后需在新基线上重跑。

```sh
scripts/engine-test.sh slim --only '^(persistent-context|cookie-host|cookie-file|cookie-file-options|lifetimes-javascript|rust-engine|go-check_hooks)$'
PYTHONPATH=bindings/python python3 tests/engine/persistent_context.py
```

以上两条命令用于 Linux，持久化测试保留默认沙箱。Linux 有可用的桌面钥匙串时设置 `ENGINE_TEST_PERSISTENT_COOKIES=1` 可加测系统密钥。测试使用回环站点和临时用户目录。

Windows 的 Python 宿主通过 `--no-sandbox` 启动辅助进程，验证文件密钥、宿主密钥和系统密钥，以及并发首次创建、异常退出后的锁释放。另一个测试 `win-context-sandbox` 使用链接沙箱库的原生宿主，不传该参数。它在同一站点、同一目录启动两次，写入并读回持久 Cookie、localStorage 和 IndexedDB。真机检查确认目录继承根目录的访问权限，标记文件单独保护。[Windows 测试步骤](../WINDOWS.md#testing-without-building-there)列出了复跑命令。

macOS 的 [持久化测试](../MACOS.md#persistent-contexts) 保持沙箱开启，把框架复制到启动 Python 的符号链接旁。网络服务启动线程从进程路径服务取得默认数据目录，避免退出期间访问已析构的 Profile。除标准套件的私有钥匙串模拟外，原生宿主还用独立的系统钥匙串验证了锁定拒绝、同进程重试和重启读回。额外把系统调用延迟到 64 秒后，首次打开约 60 秒超时，随后在同一进程重试成功。未测试用户登录钥匙串的交互授权弹窗。

---

## 5. 验收测试

在 [engine-test.sh](../../scripts/engine-test.sh) 中新增 `persistent-context` 测试套件。由父测试进程连续启动两次独立的宿主进程并连接同一个本地测试站点与端口，页面写入后显式等待 IndexedDB 事务提交完成，再正常退出重启。

| 测试场景 | 预期结果 |
| --- | --- |
| 默认 Profile、Context A、Context B、临时 Context 对同源同名键写入不同值 | 只有 A 的第二个窗口读到 A 的值，其余上下文互不串扰 |
| 完全退出后重启，调换打开顺序（先 B 后 A） | 持久 Cookie、`localStorage`、`IndexedDB` 按各自目录恢复；临时 Context、会话 Cookie 和 `sessionStorage` 不恢复 |
| 同进程重复打开同一名称，或第二进程同时打开同一目录 | 仅首个打开成功，竞争方明确返回占用，且不回退到默认 Profile |
| 在页面回调内调用关闭，随即重开，待后台释放后再重开 | 释放前返回占用，释放后重开成功且数据完整，无崩溃、无死锁 |
| 非法 JSON、未知键、`memory` 模式附带 `name`、`persistent` 缺 `name` | 在任何文件 I/O 之前拒绝并返回明确错误 |
| 非法名称、只读目录、路径别名、符号链接逃逸、临时根目录 | 均返回可诊断错误，不向其他目录写入任何文件 |
| 分别在系统密钥、文件密钥、宿主密钥下重启，并模拟密钥缺失 | 密钥一致时完整恢复；密钥缺失或不可用时明确报错，不生成新密钥覆盖旧库，不泄露密钥内容 |
| 仅调用原有 API 的既有应用 | 默认 Profile 保留旧数据，无参 `zebkit_context_new()` 和 `{}` 选项均保持原有内存隔离行为 |
| 最后一次写入完成后直接退出，分别覆盖显式关闭与遗漏关闭 | 下次启动能读回两份数据 |
| 同时首次创建、遗留临时目录、持锁进程被终止 | 只有一个写入者，临时目录不阻塞重试，进程退出后可重开并读取此前已提交的数据 |
