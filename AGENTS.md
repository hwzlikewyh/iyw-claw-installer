# 安装器主分支

每次更新 `main`，都要把同一个提交推送到 GitHub 的 `hwzlikewyh/iyw-claw-installer` 和内网的 `python/iyw-claw-installer`。

在本机安装器的 `main` 工作树执行 `git push origin main` 会推送到两端。在网页上合并后，也要同步另一端。分别用 `git ls-remote <仓库地址> refs/heads/main` 核对两个仓库，确认提交哈希一致后再报告完成。
