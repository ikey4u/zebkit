# RFC 261230-03：统一的浏览器 Context 选项与持久化存储

- 状态：已实现（受管子目录模式已在 Linux、Windows、macOS 桌面端完成验证）
- 日期：2026-12-30
- 来源：[Issue #5](https://github.com/ikey4u/zebkit/issues/5)
- 参考：[zebkit.h](../../src/engine/include/zebkit/zebkit.h)、[window.h](../../src/engine/include/zebkit/window.h)、[profile.cc](../../src/engine/profile.cc)、[view.cc](../../src/engine/view.cc)、[cookies.cc](../../src/engine/cookies.cc)、[cookie_key_file.cc](../../src/engine/cookie_key_file.cc)、[client_defaults.cc](../../src/engine/client_defaults.cc)、[API.md](../API.md#independent-browser-contexts)

在此之前，zebkit 的浏览器上下文非黑即白：默认 Profile 可以通过 `--user-data-dir` 落盘，但整个进程只有一份；`zebkit_context_new()` 可以按需创建彼此隔离的上下文，但固定运行在内存中（`off_the_record = true`），进程一退数据即空。多账号桌面应用需要把两者合二为一——同一个进程里并行跑多套隔离上下文，退出重启后各自的数据依然完好。

本 RFC 通过统一的选项入口 `zebkit_context_new_with_options()` 与异步释放通知 `zebkit_context_close_async()` 补齐这项能力。配套用法与示例见 [API.md](../API.md#independent-browser-contexts) 和 [examples/persistent_context.py](../../examples/persistent_context.py)。

---

## 1. 背景与范围

在 zebkit 里，**Context** 代表一份独立的数据容器（管理 Cookie、`localStorage`、`IndexedDB` 等），**View** 代表一个具体的网页窗口，每个 View 必须归属于某个 Context。以同时登录两个账号的应用为例：账号 A 的多个窗口共用同一套登录态，与账号 B 彻底隔离，且重启后两个账号的状态都能恢复。

| 上下文类型 | 创建与开页方式 | 数据共享范围 | 正常重启后 |
| --- | --- | --- | --- |
| 默认 Profile | 不单独建 Context，直接调 `zebkit_view_new(...)`（等价于 `zebkit_view_new_in(NULL, ...)`） | 所有使用默认 Profile 的页面 | 使用同一持久化 `--user-data-dir` 时可恢复 |
| 独立内存 Context | `ctx = zebkit_context_new()` 或 `zebkit_context_new_with_options("{}", &err)`，再调 `zebkit_view_new_in(ctx, ...)` | 归属该 `ctx` 的页面 | 仅存内存，退出后清空 |
| 独立持久化 Context | `ctx = zebkit_context_new_with_options("{\"storage\":{\"mode\":\"persistent\",\"name\":\"account-a\"}}", &err)`，再调 `zebkit_view_new_in(ctx, ...)` | 归属该 `ctx` 的页面 | 同一根目录、同名子目录且加密密钥一致时可恢复 |

首版验收三类持久化站点数据：持久 Cookie、`localStorage` 与 `IndexedDB`。会话 Cookie 和 `sessionStorage` 保持浏览器标准语义，不跨重启保留；窗口布局、JS 堆和运行期临时授权不在保存范围内；HTTP 缓存与 Service Worker 沿用 Chromium 原有落盘机制，不单独承诺离线应用恢复。

---

## 2. 统一接口与目录模型

### 2.1 为什么采用“统一 JSON 选项 + 受管子目录”

主流桌面浏览器嵌入框架在多 Profile 持久化上已经收敛到两点共识：

- **单一构造入口承载全部选项**：CEF 用 `CefRequestContext::CreateContext(settings)` 统一创建内存和落盘上下文；zebkit 自身也在启动和窗口层建立了 `zebkit_init_with_settings()`（[zebkit.h](../../src/engine/include/zebkit/zebkit.h)）和 `zebkit_view_new_with_options()`（[window.h](../../src/engine/include/zebkit/window.h)）的 JSON 选项风格。相比单独加一个只管持久化的 `zebkit_context_new_persistent()`，统一入口让后续按上下文扩展 `proxy`、`userAgent`、`cookies` 时无需再改 C ABI。
- **在单一用户数据根目录下托管子目录**：WebView2（同为 Chromium 多 Profile 架构）用单一 `userDataFolder` 配合逻辑 `ProfileName` 管理多账号，WKWebView 用 `WKWebsiteDataStore(forIdentifier:)` 由引擎托管路径布局。把持久化上下文收口在 `--user-data-dir` 之下，天然贴合 Chromium 单根沙箱和引擎级密钥保护，避免各平台外部目录授权的脆弱性。

### 2.2 C API 与多语言绑定

保留 `zebkit_context_new()`、`zebkit_view_new_in()` 和 `zebkit_context_close()` 不变（`zebkit_context_new()` 等价于传 `NULL` 或 `"{}"`），新增统一构造函数和异步关闭通知。错误返回沿用 [zebkit.h](../../src/engine/include/zebkit/zebkit.h) 的 `char **error` 约定（调用方用 `zebkit_free()` 释放，不需要时传 `NULL`）：

```c
ZEBKIT_API zebkit_context *zebkit_context_new_with_options(
    const char *options_json, char **error);

ZEBKIT_API bool zebkit_context_close_async(
    zebkit_context *context, zebkit_task_func done, void *data);
```

典型调用方式：

```c
/* 在引擎线程上调用；由宿主持有 ctx，直至不再需要该账号上下文。 */
char *error = NULL;
zebkit_context *ctx = zebkit_context_new_with_options(
    "{\"storage\":{\"mode\":\"persistent\",\"name\":\"account-a\"}}",
    &error);
if (!ctx) {
    /* 处理 error 后用 zebkit_free(error) 释放；切勿把 NULL 传给 zebkit_view_new_in() */
    zebkit_free(error);
    return;
}

zebkit_view *view = zebkit_view_new_in(ctx, "https://example.com", 1024, 768);
if (!view) {
    zebkit_context_close(ctx);
    return;
}
/* 同一账号的后续窗口复用同一个 ctx；如需释放后立即重开，改用 zebkit_context_close_async()。 */
```

各语言绑定与现有的 `View` 选项接口保持对称：

| 语言 | 带选项创建 | 异步关闭通知 | 兼容性 |
| --- | --- | --- | --- |
| C | `zebkit_context_new_with_options(json, &error)` | `zebkit_context_close_async(ctx, done, data)` | 保留 `zebkit_context_new()`、`zebkit_context_close()` |
| Rust | `Context::new_with_options(json)` | `context.close_async(done)` | 保留 `Context::new()`、`close()` |
| Go | `NewContextWithOptions(options)` | `context.CloseAsync(done)` | 保留 `NewContext()`、`Close()` |
| Python | `Context(options=None)` | `context.close_async(done)` | 无参保持内存临时上下文 |
| 宿主 JS | `new zebkit.Context(options)` | `await context.closeAsync()` | 无参保持内存临时上下文 |

注意 `zebkit_view_new_in(NULL, ...)` 表示使用默认 Profile。各绑定层在创建失败时直接返回错误或抛出异常，避免静默回退到默认 Profile。

### 2.3 JSON 选项结构与错误前缀

与 `zebkit_init_with_settings()` 和 `zebkit_view_new_with_options()` 一致，JSON 在任何文件 I/O 之前整体验证，未知键、类型错误或非法组合直接拒绝：

```json
{
  "storage": {
    "mode": "persistent",
    "name": "account-a"
  }
}
```

首版仅定义 `storage` 对象（省略或传入 `NULL` / `{}` 等价于 `{"storage":{"mode":"memory"}}`）：

- `storage.mode`：`"memory"`（默认）或 `"persistent"`。
- `storage.name`：`mode` 为 `"persistent"` 时必填，为 `"memory"` 时禁止传入。要求使用内部账号标识（不直接拿邮箱、令牌或网页输入拼路径），限定为 1–64 个小写 ASCII 字母、数字、`-` 或 `_`，并拒绝 Windows 保留设备名（`con`、`aux`、`prn`、`nul`、`com1`–`com9`、`lpt1`–`lpt9`）、路径分隔符、`..`、符号链接及重解析点。

创建失败时，`*error` 以冒号前的稳定前缀区分错误类别，方便上层做重试或提示判断：

- `invalid:`：JSON 语法错误、未知字段、非法名称，或目录缺少/不匹配归属标记；
- `busy:`：目录已被当前进程或其他进程打开、正处于异步关闭阶段，或嵌套触发了另一次 Context 创建；
- `unavailable:`：引擎未配置持久化根目录、处于退出流程、文件系统操作失败，或 Cookie 加密密钥不可用。

将来如确认需要支持 `<user-data-dir>` 之外的绝对路径或单上下文覆盖项，可在 `storage` 下扩展与 `name` 互斥的 `directory`，或在顶层复用 `startup_settings` 的 `proxy`、`userAgent`、`cookies` 键名，不破坏既有 ABI。

### 2.4 磁盘布局与沙箱边界

宿主继续通过 `--user-data-dir`（或启动配置 `profileDirectory`）指定私有本地根目录，受管持久化上下文统一落在 `<user-data-dir>/Contexts/<name>/`（根目录本身支持中文等 Unicode 路径）：

```text
<user-data-dir>/
    Network/                    默认 Profile
    Contexts/
        account-a/
            .zebkit-context-v1
            Network/
            Local Storage/
            IndexedDB/
        account-b/
            ...
```

这种布局直接复用两项现有机制：

- **单根沙箱边界**：[client_defaults.cc](../../src/engine/client_defaults.cc) 中的网络与存储服务目录统一通过 `PathService::Get(kUserDataPath)` 返回根目录，[profile.cc](../../src/engine/profile.cc) 在 Windows 上也将 `kUserDataPath` 加入 `SetExtraNoExecuteAllowedPath`。子目录天然位于既有沙箱授权范围内。
- **文件密钥丢失保护**：[cookie_key_file.cc](../../src/engine/cookie_key_file.cc) 的 `HasCookies()` 会递归扫描 `<user-data-dir>`（上限 64 层）检测已有 `Cookies.host`，防止密钥丢失时静默生成新密钥覆盖旧库。

如果引擎启动时未提供持久化根目录而回退到了临时目录（[profile.cc](../../src/engine/profile.cc) 中的 `TemporaryUserData()`），`mode: "persistent"` 会直接返回 `unavailable:`。若后续 Issue #5 集成方明确要求根目录之外的绝对路径，须先在三个桌面平台补齐外部目录沙箱授权、跨目录密钥丢失检测与路径冲突验证，再考虑放开 `storage.directory`。

---

## 3. 引擎实现要点

### 3.1 独立路径与内存隔离

[view.cc](../../src/engine/view.cc) 中无参 `zebkit_context_new()` 直接转发给 `zebkit_context_new_with_options(nullptr, nullptr)`。[Profile::OpenContext](../../src/engine/profile.cc) 在碰触磁盘之前先解析并校验全部 JSON 选项；对持久化模式，先确认存在持久化根目录、完成密钥探测并拿到受管子目录的排他锁，再把该路径传给 `Profile` 构造函数，在初始化 `SimpleFactoryKey`、`SimpleKeyMap` 和各项 `BrowserContext` 服务前设好 `path_`，同时保持进程全局 `kUserDataPath` 不变。

对内存临时 Context，`Profile::GetOriginTrialsControllerDelegate()` 直接返回 `nullptr`，避免和默认 Profile 共用 `kUserDataPath` 下的 Origin Trials 磁盘存储。

### 3.2 原子发布、目录独占与残留清理

为了防止首次创建时因并发竞争或中途崩溃留下损坏目录，新账号目录先在 `Contexts/.new-<UUID>/` 下创建、写入并 `Flush()` 归属标记文件 `.zebkit-context-v1`（内容为 `zebkit-context-v1:<name>`），再以不可覆盖的方式原子改名到目标账号名（Linux 用 `renameat2(RENAME_NOREPLACE)`，macOS 用 `renamex_np(RENAME_EXCL)`，Windows 用 `MoveFileW`）。遇到不支持排他改名的旧 POSIX 内核或文件系统时，回退为在受管父目录 `Contexts/` 上持阻塞 `flock`、通过 `lstat` 确认目标不存在后再执行 `rename`。

- **跨平台权限与锁**：POSIX 上目录权限为 `0700`，标记文件以 `O_NOFOLLOW | O_CLOEXEC` 打开并校验 `fstat`（普通文件、硬链接数为 1、属主为当前有效 UID），文件锁使用 `flock(LOCK_EX | LOCK_NB)` 而非 `fcntl` 记录锁，避免同进程关闭其他文件描述符时误放锁。Windows 上 `Contexts/` 与账号子目录继承 `<user-data-dir>` 的 DACL（避免切断 AppContainer / LPAC 沙箱继承），仅 `.zebkit-context-v1` 使用私有保护 DACL，并以 `FILE_FLAG_OPEN_REPARSE_POINT` 校验后用 `LockFileEx` 排他锁定；由于 NTFS 不允许在子树仍有打开句柄时重命名父目录，Windows 首次发布前先关闭临时标记句柄，`MoveFileW` 成功后再按最终路径重新打开、加锁并复验。
- **孤儿临时目录回收**：如果在原子发布前进程崩溃，残留的 `.new-<UUID>` 不会占用账号名。之后每次新建账号时，引擎会扫描超过 24 小时的 `.new-<UUID>`，仅在目录为空或只包含可独占的空/合法标记文件时清理，遇到任何其他文件一律保留。已有账号目录如果缺少标记或标记内容不匹配，返回 `invalid:` 并保留原目录供排查。

### 3.3 Cookie 加密探测与重入控制

持久化 Context 沿用引擎统一的 Cookie 加密策略（系统钥匙串、私有密钥文件、宿主 32 字节密钥），不引入每账号独立密钥。[cookies.cc](../../src/engine/cookies.cc) 中的 `ConfigurePersistentCookies()` 按 `context->GetPath().Append(partition).AppendASCII("Network")` 定位数据库。

显式打开持久化 Context 时，引擎通过 `CookieCrypt::Available()` 向 `OSCryptAsync` 同步探测加密器是否真正可用（macOS 预留 60 秒等待钥匙串授权弹窗，其他平台 10 秒），不再出现“密钥不可用却静默回退到内存 Cookie”的问题。若超时，原请求保留在途；若系统明确返回失败，解锁钥匙串后可在同一进程再次调用创建接口触发重试（`CookieCrypt` 通过 `mojo::ReceiverSet` 维持既有管道不断连，并在上一轮初始化完成后再重建 `OSCryptAsync`）。

由于密钥探测和工作线程上的目录准备均在引擎线程通过嵌套 `base::RunLoop(kNestableTasksAllowed)` 等待，期间仍会派发其他引擎任务，因此引擎做了三层重入保护：

- 打开期间再次调用 `zebkit_context_new_with_options()` 返回 `busy:`；
- 打开期间在嵌入模式下重入 `zebkit_pump()` 返回 `false`；
- 打开期间收到 `zebkit_quit()` 会先记下推迟标志，待嵌套等待结束后取消本次创建（返回 `unavailable:` 并释放资源）再执行退出。

### 3.4 异步关闭与引擎退出排空

`zebkit_context_close(ctx)` 只关闭视图、释放运行期资源并保留磁盘数据（退出登录由业务层自行处理，首版不做目录删除、迁移或 Cookie 导出；CDP、Playwright 与无参 `zebkit_context_new()` 继续保持临时上下文）。

句柄在调用 `zebkit_context_close()` / `zebkit_context_close_async()` 后立即失效，目录锁则由 `ClosedProfile` 一直持有到后台清理完成。[window.cc](../../src/engine/window.cc) 在 `Window::~Window()` 触发 `ContextWindowClosed()` 通知，消除固定轮询延迟；待所有窗口和渲染进程退出后，`ClosedProfile` 向已加载的每个 `StoragePartition` 发起 Cookie 刷盘（`FlushCookieStore`）、本地存储清理（`CleanUpStorage`，在同一 Mojo 管道上排在 `Flush()` 之后）以及 IndexedDB 逐桶关闭（`GetAllBucketsDetails` + `ForceClose`），全部完成或服务断连后才析构 `Profile`、释放目录锁并回调 `done`。

引擎在 `BrowserMainParts::PostMainMessageLoopRun()` 退出时，会通过 `DestroyClosedProfiles()` 自动接管所有尚未手动关闭的活跃 Context（`ActiveContexts()`）与正在关闭的 Context，合计最多等待 5 秒完成刷盘与释放，超时记录错误后强制清理。宿主 JS 脚本退出时（`~zebkit_script()`）也会自动关闭其持有的 Context。需要注意的是，`done` 回调确认的是资源与目录锁已释放，并不能替应用保证尚未提交的 IndexedDB 事务或异常崩溃中断的写入不丢失。

---

## 4. 实现与验证状态

C API 与 Rust、Go、Python、宿主 JS 四端绑定均已完成，并在 Chromium 157.0.8103.38 上完成三平台验证（待后续 [M160 升级](261230-02-chromium-roll.md) 后在新基线重跑）：

- **Linux x64**：完整 `scripts/check.sh`（严格模式，含 `glibc-test.sh` 和 `web-bench.sh --check`）241 组通过（2 项原定跳过：无本机 Chrome 对照与 setuid 需 root）。持久化测试保留默认沙箱，覆盖文件密钥、宿主密钥及 GNOME 系统钥匙串（`ENGINE_TEST_PERSISTENT_COOKIES=1`）。
- **Windows 11 x64（Build 26200，NTFS）**：203 组测试全部通过（6 项跳过），Rust 引擎测试 217/217 通过。`win-context-sandbox` 在默认沙箱下通过双进程启动验证持久 Cookie、`localStorage` 与 `IndexedDB` 恢复，`persistent-context` 覆盖三种密钥来源、锁竞争与异常退出恢复，并实测验证了子目录 ACL 继承与标记文件单独保护。详见 [WINDOWS.md](../WINDOWS.md#testing-without-building-there)。
- **macOS arm64**：在 macOS 27.3.1 虚拟机和物理 Apple M4（macOS 27.0.1）上带默认沙箱通过 `persistent-context`（文件、宿主与私有钥匙串模式），并在独立系统钥匙串下实测验证了锁定拒绝、同进程解锁重试及 60 秒超时恢复；物理机同步复测了虚拟机上曾受环境影响的 5 组用例（全通过）。系统登录钥匙串的交互授权弹窗尚未实测。详见 [MACOS.md](../MACOS.md#persistent-contexts)。

Linux 上复跑定向回归的参考命令：

```sh
scripts/engine-test.sh slim --only '^(persistent-context|cookie-host|cookie-file|cookie-file-options|lifetimes-javascript|rust-engine|go-check_hooks)$'
PYTHONPATH=bindings/python python3 tests/engine/persistent_context.py
```

---

## 5. 验收测试矩阵

[tests/engine/persistent_context.py](../../tests/engine/persistent_context.py) 已注册到 [scripts/engine-test.sh](../../scripts/engine-test.sh)（Windows 另配原生沙箱测试 [tests/engine/script/persistent_context.mjs](../../tests/engine/script/persistent_context.mjs)），通过连续启动独立宿主进程访问同一回环站点和端口验证跨重启行为：

| 测试场景 | 预期结果 |
| --- | --- |
| 默认 Profile、Context A、Context B、临时 Context 对同源同名键写入不同值 | 只有 A 的第二个窗口读到 A 的值，其余上下文互不串扰 |
| 完全退出后重启，调换打开顺序（先 B 后 A） | 持久 Cookie、`localStorage`、`IndexedDB` 按各自目录恢复；临时 Context、会话 Cookie 和 `sessionStorage` 不恢复 |
| 同进程重复打开同一名称，或第二进程同时打开同一目录 | 仅首个打开成功，竞争方返回 `busy:`，且不回退到默认 Profile |
| 在页面回调内调用 `close_async`，释放前重开、释放后再重开 | 释放前返回 `busy:`，回调触发后重开成功且数据完整，无崩溃、无死锁 |
| 非法 JSON、未知键、`memory` 模式附带 `name`、`persistent` 缺 `name` | 在任何文件 I/O 之前返回 `invalid:` |
| 非法名称、只读目录、路径别名、符号链接逃逸、临时根目录、损坏标记 | 返回对应的 `invalid:` 或 `unavailable:` 错误，不破坏已有目录 |
| 分别在系统密钥、文件密钥、宿主密钥下重启，并模拟密钥缺失或无密钥服务 | 密钥一致时完整恢复；密钥不可用时返回 `unavailable:`，不生成新密钥覆盖旧库 |
| 仅调用原有 API 的既有应用 | 默认 Profile 保留旧数据，无参 `zebkit_context_new()` 和 `{}` 选项均保持原有内存隔离行为 |
| 最后一次写入完成后不额外等待直接退出（覆盖显式关闭与遗漏关闭） | 引擎退出排空完成刷盘，下次启动能读回两份数据 |
| 双进程同时首次创建、残留超期临时目录、持锁进程被强杀（`SIGKILL` / `_exit`） | 仅一方胜出且败方收到 `busy:`，残留目录自动清理且不阻塞账号名，强杀后可正常重开并读取已提交数据 |
