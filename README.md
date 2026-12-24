# TrafficMonitor Disk Space Plugin

一个用于 [TrafficMonitor](https://github.com/zhongyang219/TrafficMonitor) 的轻量插件，实时显示：

- `C:` 的剩余容量
- `D:` 的剩余容量

插件只显示剩余容量，例如 `128.4 GB`，不会显示总容量。若盘符不存在或暂时无法访问，则显示 `--`。

## 安装

1. 根据 TrafficMonitor 的架构选择 DLL：
   - 64 位：`dist/x64/DiskSpace.dll`
   - 32 位：`dist/Win32/DiskSpace.dll`
2. 将 DLL 复制到 `TrafficMonitor.exe` 同级的 `plugins` 文件夹中。
3. 完全退出并重新启动 TrafficMonitor。
4. 在任务栏窗口上右键，打开“显示设置”，勾选“C盘剩余容量”和“D盘剩余容量”。

TrafficMonitor 从 1.82 版起支持插件；建议使用当前正式版。

## 构建

需要 Visual Studio 2022 C++ Build Tools（MSVC v143）和 Windows 10/11 SDK。

```powershell
.\build.ps1
```

脚本默认同时构建 x64、x86，并运行对应架构的 DLL 加载与接口冒烟测试。也可只构建一种架构：

```powershell
.\build.ps1 -Architecture x64
.\build.ps1 -Architecture x86
```

## 实现说明

- 使用 Windows `GetDiskFreeSpaceExW` 获取当前用户实际可用的剩余字节数。
- 在 TrafficMonitor 调用 `ITMPlugin::DataRequired` 时统一刷新 C、D 两个项目。
- 容量按 1024 进制自动显示为 KB、MB、GB 或 TB。
- 使用 TrafficMonitor 插件 API v7，不依赖 MFC 或额外第三方 DLL。

## 第三方接口

`include/PluginInterface.h` 改编自 MIT 许可的
[`zhongyang219/TrafficMonitorPlugins`](https://github.com/zhongyang219/TrafficMonitorPlugins)。
原作者版权声明已保留。

