# TrafficMonitor Plugins

**简体中文** | [English](README.en.md)

在 [TrafficMonitor](https://github.com/zhongyang219/TrafficMonitor) 任务栏窗口查看 **Codex、Gemini、Claude 的 5 小时和 7 天额度**，以及 C、D 盘剩余空间。三个插件可以按需安装。

[下载 x64](https://github.com/Assassinofcreed/TrafficMonitor-Plugins/releases/latest/download/TrafficMonitor-Plugins-x64.zip) · [下载 x86](https://github.com/Assassinofcreed/TrafficMonitor-Plugins/releases/latest/download/TrafficMonitor-Plugins-x86.zip) · [全部版本](https://github.com/Assassinofcreed/TrafficMonitor-Plugins/releases)

| 插件文件 | 显示项目 | 数据来源 |
| --- | --- | --- |
| `ClaudeUsagePlugin.dll` | Codex 5h / 7d、Claude 5h / 7d | 本机 Codex 和可选的 Claude 网页辅助程序 |
| `AntigravityQuota.dll` | Gemini 5h / 7d | Antigravity CLI 的 `/usage` |
| `DiskSpace.dll` | C盘剩余容量、D盘剩余容量 | Windows 当前用户可用空间，无法读取时显示 `--` |

## 安装

1. 按 **TrafficMonitor 进程的位数** 下载压缩包。请使用支持插件 API v8 的版本，磁盘插件单独使用时支持 API v7。
2. 完全退出 TrafficMonitor。解压后把需要的 DLL 复制到 `TrafficMonitor.exe` 同级的 `plugins` 文件夹。**只用 Codex** 时只复制 `ClaudeUsagePlugin.dll`，无需复制同名文件夹。
3. 按下方说明配置所需服务。重新启动 TrafficMonitor，右键任务栏窗口，在“显示设置”中勾选需要的项目。

## 额度数据与隐私

- **Codex** 需在本机登录 Codex，建议将 `codex.exe` 加入 PATH。插件通过本地 Codex app-server 读取额度，可能读取 Codex 账号标识、会话文件和缓存。共用 DLL 即使只勾选 Claude 也可能访问本地 Codex 数据。
- **Gemini** 需安装并登录 Antigravity CLI。插件在 `%LOCALAPPDATA%\agy\bin` 或 PATH 中查找 `agy.exe`，后台调用 `agy -p "/usage" --output-format json --print-timeout 20s`，将结果缓存在 `%LOCALAPPDATA%\trafficmonitor-antigravity-quota-plugin`。这里显示的是 Antigravity 的 Gemini 额度。
- **Claude** 需同时复制 `plugins\ClaudeUsagePlugin\` 文件夹。安装支持 `node:sqlite` 的 Node.js 22 或更新版本以及 Edge 或 Chrome。在 TrafficMonitor 目录执行以下命令完成首次登录。

```powershell
powershell -ExecutionPolicy Bypass -File .\plugins\ClaudeUsagePlugin\claude-web-helper.ps1 login
```

安装此辅助程序后，插件可自动启动后台监视。它使用独立的浏览器配置保存登录 Cookie，并向 claude.ai 请求用量。详见 [AI 插件隐私说明](AIUsage/PRIVACY.md)。请勿公开浏览器配置、账号文件、会话记录或本机额度缓存。显示值可能来自缓存，以服务端为准。

## 从源码构建

安装 Visual Studio 2022 C++ Build Tools、MSVC v143、对应架构的 MFC 和 Windows SDK。在项目根目录运行以下命令。

```powershell
.\build.ps1
.\package.ps1
```

默认构建 x64 和 x86，并运行磁盘插件加载测试和 Gemini 额度计算、图标测试。两个脚本均支持 `-Architecture x64` 或 `-Architecture x86`。安装包生成在 `dist` 下。AI 服务登录和实际额度显示需单独验证。

## 来源与许可

- DiskSpace 使用 [MIT 许可](LICENSE)，接口来源见 [第三方声明](THIRD_PARTY_NOTICES.md)。
- Codex / Claude 插件基于 [bemaru/trafficmonitor-ai-usage-plugin](https://github.com/bemaru/trafficmonitor-ai-usage-plugin/tree/9549877) 修改，加入 Codex app-server 读取、额度估算和自定义绘制。保留 [Anti-996 License 1.0 (Draft)](AIUsage/LICENSE) 和 [原项目声明](AIUsage/NOTICE.md)。
- Gemini 插件与共享绘制代码沿用 [Anti-996 许可](AIUsage/LICENSE)。TrafficMonitor v8 接口保留 Zhong Yang 的版权声明和 [上游许可](LICENSE-TrafficMonitor)。

本项目为非官方插件合集，不含 TrafficMonitor 主程序。
