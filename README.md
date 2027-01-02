# 多品牌安装向导

C++17 + wxWidgets 3.2 原生安装向导。原助理（`iyw`）、云助理（`yun`）和连助理（`lian`）分别使用自己的名称和 Logo，共用 `iyw-claw` PC 包。Windows 向导采用 32 位入口，按目标系统和架构选择 Fusion 制品。

0.2.33 修复 Windows 更新完成后可能提示「系统错误 1」的问题。向导找不到桌面时会尝试通过已打开的文件资源管理器启动应用。手动重试启动时仍会请求恢复更新前的会话。详见[启动修复记录](docs/windows-launch-repair.md)。

0.2.32 修复 Windows 新装时 Node.js 深层目录的临时文件路径过长问题。升级时，保留的可选组件须与本机已验证记录完全一致，必需组件和新下载的组件仍逐一核对所选计划。

0.2.31 由安装向导接管运行环境的安装、检查和维护。Windows 请求超时时保留系统错误码，并区分发送请求失败和等待服务响应超时，方便定位确认应用版本时的故障。

0.2.30 优化 Windows 应用内更新。下载和准备期间只在桌面端显示进度，应用退出后向导再接手安装，直接显示当前进度。静默更新不显示进度窗口。准备失败时可以留在原应用内处理。

0.2.29 修复 Windows 10 和 11 在 PowerShell 受限时可能无法完成安装的问题。安装向导可识别指向本地目录的安装位置，继续检查应用内部的重定向。升级和重试会复核应用包与环境缓存，已有文件通过校验后可直接使用。

0.2.28 新增连助理品牌，使用用户提供图稿第 3 页的金色图形标和 Stable 更新通道。
Windows 更新会提前核对旧应用目录的改名权限，并最多等待约 30 秒释放短暂占用。
持续占用或权限拒绝时保留旧应用，诊断记录改名错误和 DELETE 访问检查结果。

## 下载渠道安装包

打开 [Build installers](https://github.com/hwzlikewyh/iyw-claw-installer/actions/workflows/build.yml)，选择对应的构建记录，在 **Summary → Artifacts** 按系统和品牌下载。

| 系统 | 原助理 | 云助理 |
| --- | --- | --- |
| Windows | `windows-universal-iyw` | `windows-universal-yun` |
| macOS（Intel / Apple Silicon） | `macos-universal-iyw` | `macos-universal-yun` |
| Linux x64 | `linux-x86_64-iyw` | `linux-x86_64-yun` |
| Linux ARM64 | `linux-aarch64-iyw` | `linux-aarch64-yun` |

Windows 的 `windows-signing-input-<brandId>` 供签名任务使用。对应品牌的 **Sign Windows installer** 成功后即可下载表中的成品。解压云助理的下载文件后可直接运行 `yun-Setup-windows.exe`，也可从随附的 `yun-Setup-windows.zip` 解压运行 `云助理安装向导.exe`。Releases 页只列出已添加到对应发布版本的附件。

## 版本记录

0.2.26 统一原助理、云助理和后续品牌的更新进度窗。已有安装更新时，只显示「更新中」、连续进度条和总百分比，完成后自动启动应用。首次安装保留位置选择等向导步骤。

Windows 交互式安装在请求管理员权限前验证向导签名和发布者。校验失败会停止安装。直接安装遇到应用包占用时自动重试；使用其他管理员账户授权时，默认安装位置属于该账户。

0.2.21 发布完整平台下载目录，Windows 包包含 0.2.20 的修复；macOS/Linux 复用未改动的 0.2.19 制品。

0.2.20 修复残留应用目录阻断重装，并增加当前用户 Windows 身份的自动修复、重建和失败回滚。详见[安装修复记录](docs/windows-install-repair.md)。

0.2.19 修复 Windows 直接安装时的应用目录切换。环境助手改用独立工作目录，目录被短暂占用时自动重试；仍无法切换时从已校验安装包重新部署。

0.2.18 恢复小体积向导，WebView2 改为安装时按需获取；主程序包遵从后台下载大小策略。

Windows 向导不内嵌 WebView2 独立运行库，构建产物必须小于 32 MiB，以兼容旧客户端。
已有可用 WebView2 时直接复用。0.2.27 在支持的 x64 Windows 上优先使用向导同目录的
`MicrosoftEdgeWebView2RuntimeInstallerX64.exe`。配套离线包的 SHA-256 为
`e5b687c6ac28691e4d367f2f697e702f387cac7d41c3eacb28a81af1661ad81b`，
向导核对摘要和 Microsoft Authenticode 签名。其他情况下使用微软在线引导器，由微软选择架构。
在线补装失败后，仅在支持该运行库的 x64 Windows 上下载微软独立安装包。安装前验证
Microsoft Authenticode 签名，安装后核对当前用户的注册项和运行库文件。
主程序包遵循 Fusion 更新响应的 `max_artifact_bytes`，并保留 1 GiB 安全上限；旧后台
未返回该字段时仍接受 1 GiB 内的主包。已下载更新的交接由客户端先检查后台上限。

0.2.13 统一 Windows 正式签名发布链路，补充安装器发布者元数据，并改进跨平台解包失败诊断。

0.2.12 支持在 Windows 直接安装时恢复旧安装器中断的事务。向导会校验旧备份、保留未完成的应用文件并继续安装。
应用内更新时，向导准备好后通知原助理自行退出。手动安装时，向导向匹配的旧应用窗口请求关闭。最多等待 60 秒，仍有占用就停止并提示保存任务、退出后重试。

0.2.11 在启动时检查已有 Windows 安装，兼容当前用户、所有用户及 32/64 位注册表。
识别到旧版后显示版本和原安装位置，按钮切换为更新；旧记录中的 app 子目录会还原到安装根目录，失效记录会跳过。

Windows 更新后提示“无法打开此应用”的本机根因、修复记录和下载流量核验见[启动修复记录](docs/windows-launch-repair.md)。

0.2.10 修复 Windows 7 WMF 5.1 本地安装、重启后续装及更新时的系统 API 兼容；
同时保留更新期间的文件释放和应用身份检查。详见 [Win7 统一入口](docs/win7-unified-entry.md) 与
[Windows 更新锁与重试](docs/update-lock-retry.md)。

0.2.9 修复应用内更新时向导自身锁住 app 目录，以及失败后重试复用已失效的父进程；
中文诊断日志显式写入 UTF-8 BOM。详见 [更新与重试修复](docs/update-lock-retry.md)。

0.2.8 接通 Win7 x64/x86 的统一更新交接，保留旧 NSIS 更新兼容；
微软前置组件和应用包准备完成后才通知旧应用退出。详见 [Win7 统一入口](docs/win7-unified-entry.md)。

原助理历史 Windows 签名包见 [v0.2.22 下载页](https://github.com/hwzlikewyh/iyw-claw-installer/releases/tag/v0.2.22)。
向导在线下载 Fusion 当前稳定版；有直接载荷时直接部署，历史版本沿用 NSIS 兼容路径。
2026-11-16 回读线上稳定版为 0.1.333，0.1.340 已撤回；本轮保持该状态。
详细范围和验收见 [安装兼容修复](docs/optional-browser-hotfix.md)。

源码仓库：[hwzlikewyh/iyw-claw-installer](https://github.com/hwzlikewyh/iyw-claw-installer)。
历史候选：[0.1.0 三端包](https://github.com/hwzlikewyh/iyw-claw-installer/releases/tag/v0.1.0)。
三端构建方式、产物格式和运行依赖见 [构建说明](docs/builds.md)。

## 使用

运行对应品牌的 Windows 安装向导 → 开始安装 → 确认位置 → 下载并安装 → 启动该品牌的助理。
这是接入正式分发的程序，确认安装会实际部署或更新应用。
每次重新查询 Fusion stable 通道，允许升级、同版本复用和回退；不阻止高版本回退到后台稳定版。
相同版本且签名有效的主程序会跳过下载与重新安装。

## 主包与预置环境

主包来自 Fusion 的当前系统稳定版选择接口；环境来自与该版本、系统、架构精确绑定的
`POST /app-updates/v1/environment/resolve`。不能把后台目录中的全部条目等同于当前平台已发布制品。
实际下载清单以服务器过滤 `installOnInitialize`、生命周期、制品状态及绑定后的结果为准。

当前 Windows x64 计划包括 Node、Git、uv、Chromix、agent-browser、OfficeCLI、Agent Reach、
电脑操作驱动。向导不根据本机浏览器开关再删减计划。向导通过明确的组件选择补齐缺项，
结束前再次比对每个组件的版本、制品 ID、摘要身份与入口。可选组件（包括 OfficeCLI、
Agent Reach、电脑操作驱动和浏览器组件）缺失或准备失败只记录告警，安装仍完成；
预览使用应用内嵌能力，其他按需能力可在应用内修复。Node、Git、uv 等必需组件缺失及应用签名校验失败仍阻止完成；未通过摘要校验的组件不激活。
后台关闭的本地嵌入模型不下载，不恢复已经停用的本地模型架构。

## 运行环境事务

运行环境的下载、校验、解压、激活、清单提交与恢复全部由向导自身承担，应用不再分发独立的
`iyw-environment`。命令行入口不打开图形界面：

```text
<向导> environment <diagnose|check-updates|cache-update|apply-update|install-computer-driver|
  remove-computer-driver|repair|install --phase prepare|commit|recover>
  [--app-version V] [--components a,b] [--expected V] [--transaction-id T] [--progress-file P]
```

`diagnose` 输出 `{"status":"healthy|corrupt|missing"}`，健康退出 0，缺失或损坏退出 10；
其余失败在标准错误输出 `environment: <原因>`，退出码区分网络（20）、完整性（21）、
不支持（22）、占用（11）、计划不匹配（24）、权限（31）和其他失败（30）。
进度以 JSON 行写入标准输出，`--progress-file` 同时写入 ini 状态文件。
`--capabilities` 额外报告 `"environment":1`，随包向导必须具备该标记；macOS 与 Linux 的向导
同样支持该参数，`target` 分别为 `macos`（`universal`）和 `linux`（当前架构）。

安装或提交成功后，向导把自身保存为常驻副本，并在用户目录写入 `maintenance/repair.json`：
Windows 位于安装根的 `installer/`，macOS 与 Linux 位于环境根的 `installer/`（macOS 保留完整应用包）。
应用按 `IYW_CLAW_INSTALLER_PATH`、该文件或应用包内的 `wizard/wizard.json` 定位向导来修复和更新环境，
都找不到时提示重新安装应用。向导启动时按自身品牌设置 `IYW_CLAW_BRAND_HOME` 作为环境根目录。
提交后清除旧安装遗留的 `iyw-environment` 副本与 `environment-maintainer` 组件目录。
切换后旧安装需要重新安装应用，旧应用自带的更新方式不再适用于新环境。

macOS 11 的 Git 只提供基础功能：对已核验的 Git 2.53.0+dugite.4 归档，向导在受管暂存目录内
移除 LFS、凭据管理器及其不兼容运行文件，写入明确失败的提示入口，并登记 `git-basic` 入口；
其他版本不推断兼容。

## 性能上限

- 主包最多 3 路 HTTP Range 下载；先探测支持，服务器不支持时顺序下载。
- 向导预取最多 2 个包同时下载；环境准备阶段按 CPU 核数最多 4 个 worker 并行下载、解压和校验，与主包阶段分开。
- 每路固定缓冲，直接写磁盘，不把整个安装包读入内存；UI 进度最多每 100 ms 更新一次。
- 组件激活和环境清单提交保持串行；健康组件直接复用，不重复下载、解包或全量扫描。
- 版本、制品身份和入口状态匹配的已安装组件跳过下载、重装与全量内容扫描。
- 普通安装的轻量检查不保证发现非入口文件损坏或同大小内容变化；显式修复保留全量校验。
- Windows 后台安装线程使用较低调度优先级，环境准备派生的子进程同样使用较低优先级；只允许同一用户运行一个向导实例。
- 动画以实际时间推进、缓存静态画面；最小化暂停，闲置约 8 秒后停止，交互时恢复。
- 安装中每 4.5 秒轮播一组使用短句，淡出淡入并轻微上移；关闭系统动画时固定显示，完成即退出轮播。

主包校验大小、SHA-256、Windows 发布者数字签名；macOS/Linux 校验固定公钥的 minisign 签名。
下载或校验可以取消。正式安装事务开始后不强杀进程，关闭请求显示页内等待进度，完成后退出。
没有安装说明弹窗。成功后才开放“启动原助理”。

安装失败时可在结果页查看完整诊断、打开日志或复制诊断信息。
向导保留正式安装器退出码及本次新增日志，并给出对应的处理建议；没有取得具体原因时会明确说明。
日志位置、支持范围和验证边界见 [安装失败诊断](docs/installation-diagnostics.md)。

## 平台与构建

Windows：Visual Studio C++ Build Tools、CMake、wxWidgets 3.2 源码。

```powershell
./scripts/build.ps1 -WxSource <wxWidgets源码目录>
```

默认构建 Win32 统一入口；`-Architecture x64` 可构建专用 x64 入口。
当前支持 Windows 10、11。Windows 7（含 SP1）打开安装包会提示“暂不支持 Win7 系统。”，确认后退出。
Windows ARM64 和 32 位系统仍需实机验收，缺少精确平台制品时明确失败，不退回其他系统的包。

macOS/Linux：开发机准备 CMake、C++17、pkg-config、libcurl、libarchive、libsodium、
wxWidgets 源码（Linux 还需 GTK 3 开发包），运行：

```sh
WX_SOURCE_DIR=/path/to/wxWidgets ./scripts/build-unix.sh
```

macOS 支持路径为 Intel / Apple Silicon，安装向导构建基线为 11.0；按实际系统版本查询兼容应用与组件，检查签名、应用标识、版本和包内最低系统要求后部署。macOS 11 仍需兼容制品和实机验收，见 [系统兼容](docs/macos-system-compatibility.md)。
Linux 检查 glibc 2.35+、GTK 3、WebKitGTK 4.1；从签名 AppImage 解包运行，避免目标机依赖 FUSE。
两端先在用户目录暂存，保留旧 app 备份，环境和应用检查失败时恢复旧 app。
系统库缺失时提供具体包名；Node、Git、uv 等受管组件由向导自身补齐。

当前已实测 Windows 11 安装复用；macOS 通用版及 Linux x64/ARM64 已完成原生编译、
打包和欢迎窗口启动检查。更多受支持的 Windows 版本，以及 macOS/Linux 的完整安装、升级、
回退与环境补齐仍需实机验收，不能将构建成功等同于全部兼容性验收。
环境事务并入向导后，Open Computer Use 不再被无条件排除；旧应用随重新安装获得这一行为。

源码与验证记录见 `docs/design.md`、`docs/verification.md`，最新截图为 `docs/final-*.png`。
安装动效演示见 `docs/install-motion.gif`，使用隔离模拟进度录制，正式程序仍按实际进度运行。
v0.1.0 的 Windows 下载文件已完成正式 Authenticode 签名和 DigiCert 时间戳验证。
macOS 应用和 DMG 已完成 Developer ID 签名及安全时间戳验证，Apple 公证尚未完成。
Windows 新程序仍可能因 SmartScreen 下载信誉不足而提示确认，正式签名不保证立即免提示。
Windows 构建先生成短期签名输入包，再由 `iyw-signing` 自托管签名机完成正式签名、时间戳和摘要校验。校验通过后上传 `windows-universal-<brandId>`。
当前提供构建候选；依赖许可证随打包目录附带。
签名流程与验证记录见 [签名说明](docs/signing.md)。
