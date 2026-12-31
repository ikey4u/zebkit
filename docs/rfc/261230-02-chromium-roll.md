# RFC 261230-02：zebkit 的 Chromium 滚动升级策略

- 状态：已定稿（待首轮升级实测后复盘）
- 日期：2026-12-30
- 范围：桌面端内置 Chromium（Linux、macOS、Windows）及移动端共用的 Chromium 依赖（Android、iOS）
- 参考：[upstream.lock](../../upstream.lock)、[patches/README.md](../../patches/README.md)、[docs/BUILD.md](../BUILD.md)、[docs/MOBILE.md](../MOBILE.md)、[SECURITY.md](../../SECURITY.md)

M 是 Milestone（里程碑）的缩写，后面的数字就是 Chromium 的主版本号。例如，`157.0.8103.38` 属于 M157。

Chrome 从 M153 起改成了每两周发布一个大版本的节奏。对 zebkit 来说，跟着每个版本跑一遍补丁移植、跨平台构建和回归测试会严重耗散精力；反过来，如果长期不升，补丁和上游的分歧越积越多，后面每次追赶都会变成大工程。

本文定下 zebkit 的跟进节奏：**双周只读跟进、四周集中升级、尽力交付但不降验收标准**，首轮从 M157 直接升级到 **M160**。

---

## 1. 维护节奏与范围

### 1.1 双周跟进，四周升级

根据 [Chrome 双周发布说明](https://developer.chrome.com/blog/chrome-two-week-start) 和 [Chromium Dash 的 Linux Stable 记录](https://chromiumdash.appspot.com/fetch_releases?channel=Stable&platform=Linux&num=40)，2026 年 M153 到 M159 的六次大版本切换里，五次间隔 14 天，一次间隔 21 天。四周时间通常会跨过一到两个大版本。

因此把日常维护拆成两种固定动作，每 14 天交替一次：

- 第 2 周只做只读检查，看上游发了什么版本、有没有影响 zebkit 的安全公告或底层改动，记下来即可，不动代码。
- 第 4 周集中选一个最新的合适 Stable 标签，跳过期间的中间大版本和普通点更新，一次性完成补丁移植、验证与发包准备。

平时不做每日巡检、Beta 预编译或逐个小版本发包。任何时候只维护一个在验升级候选，不在旧候选还没落地时并行拉起第二轮升级。目标是在验证通过后尽快随 zebkit 正式发版，让用户拿到新引擎；如果遇到阻塞就如实延期，绝不为赶周期跳过失败测试或放松沙箱要求。

### 1.2 桌面端与移动端的边界

桌面端（Linux、macOS、Windows）统一跟随 [upstream.lock](../../upstream.lock) 里锁定的同一个 Chromium 标签。

Android 和 iOS 构建默认关闭引擎（`zebkit_build_engine = false`），页面由系统 WebView 和 WKWebView 渲染。Chromium 升级只会影响移动端共用的底层库（PDFium、Skia、HarfBuzz、ICU 等）和构建工具链，不会替换设备上的网页引擎，因此移动版 Chrome 的发布节奏不触发桌面端升级。

---

## 2. 周期执行规则

### 2.1 固定日历

周期起点定为首轮升级实际开工的日期，之后每 14 天固定轮换一次。下表以周三为例演示前两个周期（具体日期按实际开工日顺推）；某一轮如果因为阻塞延迟发包，后续检查日照旧，不跟着整体后移。

| 节点 | 示例日期 | 动作 | 产出 |
| --- | --- | --- | --- |
| 起点 | 2027-01-06 | 核对 M160 桌面 Stable 发布情况，确认标签后开始适配 | 升级候选及其标签、SHA 与验证记录 |
| 第 2 周 | 2027-01-20 | 只读跟进上游版本、安全公告和首轮交付状态 | 一条简短的跟进记录 |
| 第 4 周 | 2027-02-03 | 复查上游变化，有必要时启动新一轮升级 | 新候选，或明确的跳过 / 延期结论 |
| 第 6 周 | 2027-02-17 | 重复第 2 周的只读跟进 | 更新跟进记录 |
| 第 8 周 | 2027-03-03 | 重复第 4 周的集中升级 | 下一轮交付或阻塞记录 |

### 2.2 第 2 周：只读跟进

核对当前已发布包、`main` 上的 `upstream.lock` 和正在验证的候选版本，查看 Linux、macOS、Windows 的 Stable 发行记录以及 [Chrome Stable 更新公告](https://chromereleases.googleblog.com/search/label/Stable%20updates)。

记录新增的里程碑、与 zebkit 相关的安全修复，以及可能撞上现有补丁或平台构建的变更。上游记录暂不完整时先标明待核实，沿用上次确认过的信息。只要没有紧急安全问题，本次检查到此结束——不改 `upstream.lock`，不拉取整棵源码树，也不开新分支或触发编译。已经在跑的验证流程照常推进。

### 2.3 第 4 周：集中选版与升级

到升级窗口后，按下面顺序决定本轮动作：

1. 如果上一轮候选还没通过验证，或者已经合入 `main` 但尚未发包，优先把阻塞清掉或完成发版，不另起炉灶。确实需要放弃旧候选换新版时，说明原因、关闭旧候选后再从头验证。
2. 如果上游已经发布新的 Stable 大版本，直接从当前基线跳到最新大版本的合适补丁号，不逐代升级。
3. 如果只有同系列的点更新，仅在包含适用于 zebkit 的安全或稳定性修复时合并升一次；纯版本号递增或无关修复直接跳过。
4. 如果上游没有变化，直接结束本轮；如果发布信息不全，先挂起并写明待核实项和复查日期。

选定标签后立即冻结版本号和提交 SHA。验证期间上游再发普通小更新，统一留到下一个四周窗口处理。

### 2.4 跨平台选版规则

桌面端以 Linux Stable 为选版起点，同时对照 macOS 和 Windows 的 Stable 发布记录。不要单凭版本号末位更大就选某个标签——有时更高一位的补丁号只是更新了 `chrome/VERSION`（例如下文的 `.113` 相对 `.112`），并没有实质代码改动。

如果 macOS 或 Windows 上较新的标签确实包含适用于 zebkit 的修复，优先选取并验证包含这些修复的共同后继标签；如果暂时查不清包含关系，记下差异和受影响平台，人工确认后再定版。

### 2.5 紧急安全例外

平时订阅 Chrome Stable 安全公告。常规窗口之外，一旦出现已知在野利用，或影响 zebkit 可达组件（Blink、V8、网络栈、PDFium、媒体解码、沙箱等）的高危漏洞，立刻核对已发布包、在验候选和受影响平台。确认受影响就提前拉起包含修复的升级，必要时替换当前在验候选并完整重跑验证；如果短期内无法出包，先记下风险、临时缓解手段和下次复查时间。

紧急安全升级不打乱既定的四周日历。到了下一个常规升级窗口，如果修复已经发布且没有其他值得跟进的变化，跳过即可。需要接受一个现实权衡：非紧急的普通安全修复最多可能等待接近四周才开始适配，真正到达用户手里还要加上验证和发包时间。

---

## 3. 升级执行与补丁移植

真正动代码升级时，按下面的步骤推进，避免污染正在开发的树或丢失回退基线。

1. 先留好基线和隔离环境。记下当前 zebkit 提交、`upstream.lock`、`patches/series` 的校验和、现版安装包以及一份升级前的用户数据快照。全程在独立工作树里操作，隔离 `upstream/`、`out/` 和测试目录，不要在他人正在构建的 Chromium 源码树上直接切标签。
2. 一次切到目标标签。更新 `upstream.lock` 里的 `CHROMIUM_VERSION`，用 `scripts/fetch-upstream.sh` 同步源码和依赖。V8、Skia、PDFium、Clang 工具链和 sysroot 会随目标标签的 `DEPS` 一并更新；`DEPOT_TOOLS_COMMIT`、`ZSDK_COMMIT` 和 Playwright 锁定的版本只在遇到构建或协议兼容问题时单独评估。如果上游 FFmpeg 改动影响到平台配置，按 [BUILD.md](../BUILD.md) 重新生成对应清单（如 `FFMPEG_ONLY=linux/arm64 scripts/ffmpeg-config.sh`）。
3. 按原序移植补丁。顺着 [patches/series](../../patches/series) 逐项套用，保持追加顺序和完整文件名，不重排、不复用编号（尤其是两个不同的 `1031-*` 补丁：`1031-v8-inspector-stack-microtasks-scope.patch` 与 `1031-media-demuxer-tap.patch`）。每项记清结果：直接通过、上下文漂移、需要语义适配，或已被上游吸收。出现行号偏移或模糊匹配时必须人工复核代码逻辑；全部修完后，在干净源码树上完整重放一遍确认无残留冲突。如果某条补丁已被上游等价实现，先补行为测试证明等价，再按 [patches/README.md](../../patches/README.md) 决定是否移除。
4. 遇到难以定位的跨代回归再动用中间版本。跳过中间大版本后，如果出现既不是补丁冲突、也看不出明显上游差异的回归，可以在隔离目录里临时切到中间大版本的 Stable 标签复现一次，把问题切分到 `N → N+1` 还是 `N+1 → N+2`。中间版本只用来定位，不单独组织全平台发版。

---

## 4. 验证、发布与回退

### 4.1 Linux 快速验证

跨平台构建耗时较长，先在隔离工作树跑通 Linux slim 构建和核心定向测试，确认没有硬伤再铺开其他平台：

```sh
scripts/fetch-upstream.sh
scripts/build.sh slim --configure-only
scripts/build.sh slim
scripts/package.sh slim
scripts/engine-test.sh slim --fetch
scripts/engine-test.sh slim --only 'hook|user-agent|cdp|pdf|media|vendor'
```

跑完定向测试后核对三件事：

- 测试过滤器实际命中的用例列表符合预期，没有静默跳过。
- `upstream.lock`、`chrome/VERSION`、`zebkit_engine_version()` 和默认 CDP 产品版本完全一致；同时检查精简 UA 的主版本号、完整版本 Client Hints 以及自定义 UA 覆盖。
- 涉及持久化存储改动时做额外回归——[tests/engine/vendor.c](../../tests/engine/vendor.c) 覆盖了 LevelDB 正常关闭重开，但跨大版本读取旧库和异常退出恢复仍需要单独测。

### 4.2 全平台验证与发布前检查

- **Linux**：x64 验证 glibc 2.17 兼容（`scripts/glibc-test.sh`）、沙箱和各语言绑定；涉及 arm64 打包时按 `BUILD.md` 跑对应的交叉构建和容器测试。
- **macOS（arm64 / x64）与 Windows x64**：分别检查原生窗口、输入法与键鼠事件、GPU 后端和子进程行为。
- **Android 与 iOS**：验证共用底层库、打包产物（`zebkit.aar` / `Zebkit.xcframework`）以及系统 WebView / WKWebView 桥接。

交叉编译通过不能顶替运行验证，每轮都要分开写明“已构建”“已真机/模拟器运行”和“尚缺验证”的平台。

正式出包前按 [BUILD.md](../BUILD.md) 的既有流程走完：确定新版本号、构建各平台产物（`mise run r`）、刷新报告和发布说明，并对最终源码和包运行 `mise run check`（代码或包有改动就重跑）。对照上一版看包体积、启动时间、内存占用和 `web-bench` 结果，有明显退化先复测查清原因。发布前最后复查一遍 Chrome 最新安全公告，由人工确认放行；自动版本检测不直接触发合并或发版。

### 4.3 交付口径与延期处理

只有用户实际能下载到的正式包才算交付，在发布说明里写清内置的 Chromium 版本；已经合入 `main` 但还没发包的记为待发布。验证通过后就近随 zebkit 发布即可，不必硬等下一个检查日。

如果本轮卡在某个平台或回归上，继续对外提供上一版可用包，记清失败点、影响范围、下一步动作和复查日期，阻塞解除后尽快补发。如果连续两个确实需要升级的窗口都没能交付，暂停无关改动，优先集中拆解最耗时的补丁冲突、构建或平台问题，同时重新评估原候选的安全状态，决定继续收尾还是直接换到更新的目标标签。因上游无必要更新而主动跳过的窗口不算延期。

### 4.4 回退策略

- **发布前发现问题**：出现核心功能回归、用户数据损坏、沙箱失效或目标平台无法运行，立刻停止放行；丢弃隔离候选，或将 `upstream.lock`、补丁与适配提交整体回退，保留最小复现记录。
- **发布后发现问题**：第一时间停止推荐问题版本并告知集成方影响面，原则上优先向前修复发新版。只有在确认旧版安全风险可接受的前提下，才临时恢复上一版完整包——动态库、`zebkit-helper`、资源包与 V8 快照必须成套替换，不能混用；且未经兼容验证，不要用旧引擎直接打开新版已经写入过的用户数据目录，应切回升级前备份。如果旧版存在已知高危漏洞，则不回退，改为限制受影响功能并加急推修复版。

---

## 5. 首轮追赶基线与排查重点（M157 → M160）

首轮目标为 **Chromium M160**。等 M160 进入桌面 Stable 后，按第 2.4 节核对三个平台的发布记录，再将确认的四段版本号写入 `upstream.lock`。M158 和 M159 仅供定位回归，常规升级跳过这两版。紧急安全修复仍按第 2.5 节处理。

下表记录 2026-12-30 UTC 核对的基线。

| 项目 | 当前快照 | 说明 |
| --- | --- | --- |
| 本地 zebkit | `0.8.1`（[VERSION](../../VERSION) 与 `zebkit_version()` 一致） | zebkit 独立编号，发版时再递增 |
| 当前 Chromium | `157.0.8103.38`（提交 `a733b5afbb3b`） | `upstream.lock`、本地 `chrome/VERSION` 与引擎返回值一致，落后 Stable 两个大版本 |
| 上游桌面 Stable | Linux `159.0.8154.112`，macOS / Windows `.112` / `.113` | 据 [12 月 17 日官方公告](https://chromereleases.googleblog.com/2026/12/stable-channel-update-for-desktop_01147941507.html)，与 [Version History](https://versionhistory.googleapis.com/v1/chrome/platforms/linux/channels/stable/versions/all/releases?pageSize=3)、[Chromium Dash](https://chromiumdash.appspot.com/fetch_releases?channel=Stable&platform=Linux&num=10) 交叉核对 |
| M159 参考标签 | [159.0.8154.112](https://chromium.googlesource.com/chromium/src/+/refs/tags/159.0.8154.112)（`320e043c27115e490236803d38a3bac84239eff5`） | [159.0.8154.113](https://chromium.googlesource.com/chromium/src/+/refs/tags/159.0.8154.113) 仅改动 `chrome/VERSION`，`.112` 覆盖同样修复 |
| 回归二分参考 | `158.0.8127.107` | 来自 [M158 Linux Stable 记录](https://chromiumdash.appspot.com/fetch_releases?channel=Stable&platform=Linux&milestone=158&num=5)，仅在定位难以解释的回归时使用 |
| 补丁基线 | `c8323cf` 含 73 条补丁 | 正在开发的 Hook 补丁 `1095-blink-idl-catalog.patch` 合入 `main` 后一并纳入必测 |

参考上一次升到 M157 的提交 `bb9e94f`：当时 61 条补丁里需要动的只有 16 条，其中 12 条只是上下文偏移，真正涉及上游逻辑变化的仅 4 条（`1010`、`1031`、`1046`、`1061`）。这次从 M157 跨三个大版本升到 M160，优先检查以下四处：

- **LevelDB 与 `1054`**：`159.0.8154.112` 改了 `third_party/leveldatabase/env_chromium.cc`（关闭日志复用），正好和 `1054-leveldb-for-the-embedder.patch` 重叠。除了跑 `vendor.c`，还需要拿 M157 生成的旧库副本实测读写、重启、异常崩溃恢复、无引擎进程压缩以及非 ASCII 路径。
- **Content 嵌入层补丁（`1021`、`1046`、`1053`、`1087` 等）**：重点看窗口焦点、弹窗、权限撤销、离屏屏幕信息以及 DevTools 附加与断开时的回调顺序和对象生命周期。
- **Blink、V8 与自动化接口**：核查脚本执行、隔离世界、Playwright / Puppeteer 接入、默认 UA 与 Client Hints。如果 `1095` 已合入，额外比对生成的 WebIDL 目录与 Blink 安装表，再跑运行时 Hook 测试。
- **PDFium、FFmpeg、图形后端与沙箱**：验证页内 PDF 隔离、媒体解码与采集、不同平台 GPU 后端和子进程沙箱，不靠关闭沙箱绕过测试失败。

---

## 6. 维护记录与复盘

不必另建复杂台账，每一轮直接在对应的升级 PR 或维护议题里记一条紧凑记录即可：

- 双周跟进只写一行：日期、已发布 / `main` / 候选的引擎版本、上游桌面 Stable 与安全评估、本次决定、下次检查日。
- 进入升级后再补全：冻结的标签与 SHA、跳过的版本、重点补丁和平台风险、构建与测试报告链接、包体积和性能变化、最终发版版本（或阻塞原因与复查日），以及粗略耗时（人工、机器构建、等待平台验证和窗口外紧急介入次数）。

跑完两个完整的四周周期后，拿着这些实测数据复盘一次，重点看人工投入、临时打断次数，以及从上游发布到用户拿到包的真实延迟。如果哪些只读查询或补丁预检反复耗时间，优先把它们脚本化，选版和发布放行继续保留人工把关。
