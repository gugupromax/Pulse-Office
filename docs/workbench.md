# Pulse 文件工作台 · Windows x64

工作台用于当前目录浏览与筛选、多选、预览、批量改名和整理。全盘快搜交给独立的 Everything，归档菜单交给独立的 7-Zip。

## 安装和启动

1. 将整个 ZIP 解压到可写目录。直接运行 `app\pulse.exe` 可使用便携程序。
2. 如需安装到当前用户，双击 `Install-PulseWorkbench.cmd`。安装程序先核对所有运行文件的 SHA-256，再复制到 `%LOCALAPPDATA%\Programs\PulseWorkbench\版本-清单摘要\app`，创建“Pulse Workbench”开始菜单快捷方式。无需管理员权限。可用 `Install-PulseWorkbench.ps1 -Destination <独立目录> -NoShortcut` 自选位置。
3. 工作台单独保存主要窗口配置与会话到 `%LOCALAPPDATA%\PulseWorkbench`。安装程序不注册 Windows 服务、开机任务、全盘索引或文件关联。旧版 PulseIndex 按原安装的设置运行。工作台按版本目录更新，不会用完整版在线更新包覆盖自己。要移除此候选，退出后删除自己安装的工作台版本目录和快捷方式即可；原有 Pulse 和用户资料由用户管理。

## 搜索

使用 [voidtools Everything](https://www.voidtools.com/) 的 Windows 桌面版。支持从正在运行的窗口、服务安装路径、App Paths 和常见程序目录发现 Everything。全局搜索快捷键、双击 Ctrl（若已启用）、命令面板的全局搜索操作将打开或复用 Everything 窗口。地址栏搜索选“全部”后按 Enter 提交。结果可在 Everything 中用方向键选择、Enter 打开，用其右键菜单打开所在文件夹。索引范围、排除、排序由 Everything 管理。便携版可用环境变量 `PULSE_WORKBENCH_EVERYTHING_EXE` 指向 Everything 可执行文件的绝对路径。多个命名实例的用户可以设置进程环境变量 `PULSE_WORKBENCH_EVERYTHING_INSTANCE` 选择实例。

当前目录的 Ctrl+F 直接筛选已显示的文件；“在子文件夹中搜索”按指定目录读取。文件预览、多选、暂存栏和批量整理可以单独使用。原 PulseIndex 的全盘变更记录、卷索引管理、基于全盘索引的扩展 API 查询不随此版提供。用户主动搜索文件正文时仍可调用独立的正文和文档解析辅助程序。

## 压缩、解压与预览

使用 [7-Zip 官方 Windows 桌面版](https://www.7-zip.org/)，包含 `7zG.exe`、`7zFM.exe` 和 `7z.exe`。从安装注册表或常见安装目录查找，可识别非系统盘安装路径。选中同目录下的一个或多个项目，使用工具栏压缩或右键“用 7-Zip 压缩…”。格式、密码、分卷、输出位置和取消由官方对话框处理。对支持的压缩包可选择“用 7-Zip 解压…”或“用 7-Zip 浏览”。暂存栏的固定 ZIP 操作由官方命令行生成，成功后才发布到目标文件名。

空格键仍可在 Pulse 内预览归档目录。ZIP 中央目录和镜像沿用现有预览器。7z、RAR 优先由安装版 7-Zip 在后台只读列目录，解析进程受时间、内存与输出上限约束。外部工具不可用时尝试 Windows 系统读取组件；遇到加密或系统不支持的格式可使用“用 7-Zip 浏览”。日常菜单和预览不需要下载 Pulse 归档扩展。AI 明确指定成员别名的内部打包任务等辅助路径仍可使用系统库。缺少独立程序时，相应外部操作提示所需依赖。

## 离线 OCR 和 Word 转 PDF

随包 OCR 使用 `app\ocr-worker` 的本地识别模型。从 `workbench.2` 起，`.doc` 和 `.docx` 通过 `app\libreoffice` 转成 PDF，LibreOffice 以独立临时配置运行。使用便携模式时，请保留整个 `app` 目录。

## 本地打包

从仓库根目录执行 `build_installer.bat` 可构建并生成 `dist\PulseWorkbench-<版本>-workbench.<修订号>-windows-x64.zip`。使用 `/skipbuild` 打包已有的 `build-workbench` 程序，使用 `/buildonly` 只编译。打包读取以下准备好的目录，可用对应环境变量改用绝对路径。

| 依赖 | 默认目录 | 环境变量 |
| --- | --- | --- |
| OCR | `output\dependencies\ocr-worker` | `PULSE_WORKBENCH_OCR_DIR` |
| LibreOffice | `output\dependencies\libreoffice` | `PULSE_WORKBENCH_LIBREOFFICE_DIR` |

尚未准备依赖时，用 PowerShell 7 运行 `scripts/prepare_ocr.ps1 -Python <64位Python3.12路径>` 和 `scripts/prepare_libreoffice.ps1`。OCR 依赖安装在项目的虚拟环境中。LibreOffice 准备脚本校验官方 MSI 的 SHA-256 后提取完整运行库及许可文件。两项依赖缺失或无法完成实际识别、转换时，打包失败。Windows 发布 CI 在干净的构建目录中准备这两项依赖。

OCR 源码来自 MultiTool-Office 归档提交 `f2564d02991dd4577c8e276e9d92a65e06955f69` 的 `ocr-worker/`。依赖见 [`requirements.txt`](../office/ocr/requirements.txt)，版权与许可文件随工作台发布。
