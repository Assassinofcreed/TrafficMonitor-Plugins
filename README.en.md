# TrafficMonitor Plugins

[简体中文](README.md) | **English**

Track your **5-hour and 7-day usage limits for Codex, Gemini, and Claude** and see how much space is left on drives C: and D: in the [TrafficMonitor](https://github.com/zhongyang219/TrafficMonitor) taskbar window. Install any combination of the three plugins.

[Download x64](https://github.com/Assassinofcreed/TrafficMonitor-Plugins/releases/latest/download/TrafficMonitor-Plugins-x64.zip) · [Download x86](https://github.com/Assassinofcreed/TrafficMonitor-Plugins/releases/latest/download/TrafficMonitor-Plugins-x86.zip) · [All releases](https://github.com/Assassinofcreed/TrafficMonitor-Plugins/releases)

| Plugin | Taskbar items | Data source |
| --- | --- | --- |
| `ClaudeUsagePlugin.dll` | Codex 5h / 7d and Claude 5h / 7d | Local Codex installation and optional Claude web helper |
| `AntigravityQuota.dll` | Gemini 5h / 7d | Antigravity CLI’s `/usage` command |
| `DiskSpace.dll` | Free space on C: and D: | Space available to the current Windows user. Unavailable drives show `--`. |

## Installation

1. Download the ZIP that matches **your copy of TrafficMonitor**. Choose x64 for the 64-bit app or x86 for the 32-bit app. Use a version that supports plugin API v8. DiskSpace alone also works with API v7.
2. Exit TrafficMonitor completely. Extract the ZIP and copy the DLLs you want into the `plugins` folder next to `TrafficMonitor.exe`. **For Codex alone**, copy just `ClaudeUsagePlugin.dll`. You can skip the folder with the same name.
3. Set up the services you use below. Restart TrafficMonitor, right-click its taskbar window, and select the items you want in the display settings.

## Service setup and privacy

### Codex

Sign in to Codex locally. We recommend adding the directory containing `codex.exe` to your PATH. The plugin queries the local Codex app-server and may read account identifiers, session files, and cached data. The shared DLL may access local Codex data even if you only display Claude items.

### Gemini

Install and sign in to the Antigravity CLI. The plugin reports **Gemini limits in Antigravity**. It looks for `agy.exe` in `%LOCALAPPDATA%\agy\bin` or on PATH, runs `agy -p "/usage" --output-format json --print-timeout 20s` in the background, and caches results in `%LOCALAPPDATA%\trafficmonitor-antigravity-quota-plugin`.

### Claude

Copy the entire `plugins\ClaudeUsagePlugin\` folder alongside the DLL. Install Edge or Chrome and Node.js 22 or later with `node:sqlite` support. To sign in for the first time, run this command from the TrafficMonitor directory.

```powershell
powershell -ExecutionPolicy Bypass -File .\plugins\ClaudeUsagePlugin\claude-web-helper.ps1 login
```

Once installed, the helper can start automatically in the background. It stores sign-in cookies in a dedicated browser profile and uses them to request usage data from claude.ai. See the [privacy guide](AIUsage/PRIVACY.md) for details.

Keep browser profiles, account files, session logs, and local usage caches private. The taskbar may show cached values. Check the service directly for the latest figures.

## Build from source

Install Visual Studio 2022 C++ Build Tools, MSVC v143, MFC for the target architecture, and the Windows SDK. Run these commands from the repository root.

```powershell
.\build.ps1
.\package.ps1
```

By default, the build script builds both x64 and x86, tests loading DiskSpace, and runs the Gemini quota estimation and icon tests. Both scripts accept `-Architecture x64` or `-Architecture x86`. The packaging script writes ZIP files to `dist`. Verify sign-in and live usage data separately.

## Credits and licenses

- DiskSpace uses the [MIT License](LICENSE). See the [third-party notices](THIRD_PARTY_NOTICES.md) for the interface credits.
- The Codex and Claude plugin builds on [bemaru/trafficmonitor-ai-usage-plugin](https://github.com/bemaru/trafficmonitor-ai-usage-plugin/tree/9549877). Changes include Codex app-server integration, quota estimation, and custom rendering. The [Anti-996 License 1.0 (Draft)](AIUsage/LICENSE) and [upstream notices](AIUsage/NOTICE.md) apply.
- The Gemini plugin and shared rendering code use the [Anti-996 License](AIUsage/LICENSE). The TrafficMonitor v8 interface retains Zhong Yang’s copyright notice and [upstream license](LICENSE-TrafficMonitor).

This unofficial collection does not include TrafficMonitor itself.
