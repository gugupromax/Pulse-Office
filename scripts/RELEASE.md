# 发布流程

正式发布使用 GitHub Actions，分别生成 Windows 10 / 11 工作台 ZIP 和 Windows 8.1 安装器 EXE。版本、标签、Windows 8.1 签名密钥和更新清单配置见 [自动更新与发布](../docs/automatic-updates.md)。

本地验证使用 `build_release_ci.ps1`。`package_release.ps1` 可使用本地代码签名证书为工作台 ZIP 内的 Pulse 可执行文件签名并归档符号。运行参数为 `-CodeSigningThumbprint` 和 `-TimestampUrl`。Windows 8.1 更新清单使用独立的 ECDSA 密钥。
