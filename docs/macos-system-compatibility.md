# macOS 统一安装向导系统兼容

开始改造前，在 `feat/macos-system-compat-20261201` 工作区从旧基线 `afb68d0` 快进合入
主线 `5cd9129`；通过 GitHub API 核对后者与远端 main 一致。原工作区的未提交内容保留。

同一个 Universal 向导支持 Intel/Apple Silicon。CMake、原生库构建与包内 plist 的最低
系统统一为 11.0；打包时逐架构检查 Mach-O 的实际最低版本，防止仅改 plist 绕过门槛。

向导通过 `kern.osproductversion` 读取产品系统版本：应用查询的 `osVersion` 参数和环境
请求的 `osVersion` 字段采用同一结果。下载前检查后台返回的最低版本，Node 20/22 还需
11.0，Node 24 需 13.5。新旧系统使用同一产品与发布渠道，品牌目录和隔离约定不变。

安装与复用时读取签名应用内的 `LSMinimumSystemVersion`；在交换安装目录前拒绝不兼容包。
不会改写签名包的 plist，也不会强行安装后台误发的新系统组件。

macOS 11 的 Git 按用户确认只提供基础功能，由应用内环境助手在暂存阶段隔离 LFS 和
内置凭据管理器并记录安装模式；macOS 12+ 保留完整内容。向导继续使用同一版本查询和
环境计划，不单独发布旧系统入口。应用构建前会预检后端已支持此分发约束。

Windows 与 Linux 的现有选择规则保留。已通过 Windows 定向 C++ 语法检查、Linux 目标的
Unix 路径语法检查、Python 语法及 diff 检查。未在 macOS 编译或执行安装，也未签名、
公证、发布或修改线上分发。Fusion 必须先完成兼容元数据迁移和兼容制品准备。
