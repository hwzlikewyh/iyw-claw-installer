# 共用 PC 包与品牌安装向导

原助理、云助理及后续渠道共用 `product=iyw-claw` 的 PC 制品。每个系统和架构只构建一次 PC 包；名称、Logo 和本机隔离身份由安装向导配置提供。不创建 `iyw-claw-yun` PC 发布，不为每个品牌增加后端接口。

## 配置与构建

现有配置为 `brands/iyw/brand.json` 和 `brands/yun/brand.json`。名称使用 `displayName`，PNG 文件使用相对于配置文件的 `logo` 路径。`brandId` 是稳定的本机隔离标识，发布后不得随名称变化而修改。

```sh
python scripts/prepare-brand.py --config brands/yun/brand.json --version 0.1.374 --output .cache/yun
python scripts/build-candidate.py --kind installer --repository . --brand-directory .cache/yun -- <现有平台构建命令>
```

在管理台「安装引导版本 → 品牌管理」设置应用名称和 PNG Logo，点击「导出配置」取得包含 Logo 的 `brand.json`。将文件放到 `brands/<brandId>/brand.json`，CI 从该目录发现渠道，在三个平台分别打向导包。也可用上述命令读取本地配置与独立 PNG。生成图标需要 Pillow。

CI 的 `candidate_release_id` 可绑定同一个已登记的公共 PC 测试发布。向导检查已验证主程序中的 `IYW_BRAND_TARGETING_V1` 能力标记，确认它支持品牌配置和按品牌查询更新。Windows 渠道安装使用同一公共发布的 `app_payload_zip`。

指定 `--release-id` 后，向导使用现有版本查询接口的 beta 通道，并核对返回的发布 ID。正式向导使用 stable。后台将同一发布晋级后，候选向导可取得同一 ID 的 stable 制品。若该候选已被其他测试版替代且不在当前 stable 中，向导明确要求取得当前配置。

## 安装与更新

- Windows/Linux：配置和图标位于安装根目录的 `config/branding.json`、`config/branding/`。
- macOS：签名 `.app` 旁边保存 `<品牌名称>.app.branding/branding.json` 与图标。
- PC 启动时读取配置，设置界面名称、窗口和托盘图标、协议、凭据服务及本地目录；无配置时继续作为原助理运行。
- 各品牌使用独立的安装登记、协议、单实例标识和用户目录。原助理沿用 `.iyw-claw`，云助理使用 `.iyw-claw-yun`。
- 通用 Windows 更新向导从目标目录读取原有配置，保留名称和图标。应用更新只替换 `app`，不覆盖配置与数据。
- 固定签名的 Windows/macOS 系统分享入口仍使用原助理身份；渠道实例的手动导入收件箱独立，避免跨品牌读取分享内容。

## 候选发布

PC 候选使用最终 SemVer，GitHub Release 保持 draft/prerelease，测试通过后在现有后台晋级同一发布。不得通过重新构建、改版本或替换签名文件来冒充原制品晋级。

PC 使用现有 stable 查询按同一发布 ID 确认晋级。`promotionChannel` 可设为 `stable` 或 `beta`；用户手动选择的更新通道优先。

CI 为原助理和云助理分别构建 Windows、macOS universal、Linux x64/arm64 向导。手动运行时默认勾选 `sign_windows`，由安装向导仓库的 `iyw-signing` runner 验签并上传各品牌的 Windows 成品。macOS 使用 Developer ID 签名，公证状态见包内报告。各品牌的下载名称见[下载渠道安装包](../README.md#下载渠道安装包)。

## 验证边界

已执行定向 C++ 语法检查、Python 语法与图标生成检查；PC 只做静态审查和定向 lint，按仓库规则禁止本机构建或启动。

三端 CI、签名产物、双品牌实际安装与升级均以对应流水线结果为准。候选版本尚未登记环境绑定时跳过依赖线上环境的完整安装验收；不能把编译通过等同于完整安装通过。现有线上旧 PC 包不因向导更换 Logo 就自动具备运行时品牌能力。

同一 PC 版本在 beta 和 stable 下使用相同的已绑定运行环境组件。

公共 PC 0.1.374 和向导 0.2.23 在更新请求中携带 brandId。后台可按每个发布勾选允许接收更新的品牌。测试版转正式版沿用已保存范围；客户端在安装预下载的更新前重新检查范围。
