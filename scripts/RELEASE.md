# 发布流程

正式发布使用 GitHub Actions，生成 Windows 10 / 11 工作台 EXE 安装器、便携 ZIP 和 Windows 8.1 兼容安装器。Windows 工作台构建需要 NSIS 3。常规验证包括 PDF 文字导出、侧栏设置兼容和查重扫描。双盘回收验收单独在隔离样本上执行，见[查重说明](../docs/duplicate-files.md)。版本、标签、Windows 8.1 签名密钥和更新清单配置见[自动更新与发布](../docs/automatic-updates.md)。

本地验证使用 `build_release_ci.ps1`。`package_release.ps1` 可使用本地代码签名证书为工作台 ZIP 内的 Pulse 可执行文件签名并归档符号。运行参数为 `-CodeSigningThumbprint` 和 `-TimestampUrl`。Windows 8.1 更新清单使用独立的 ECDSA 密钥。
