# FakeM Desktop

**FakeM** 是一款面向 Windows 的原生 C++ 桌面美化与效率客户端，提供更接近 macOS 风格的视觉主题与桌面布局，同时保留 Windows 原生窗口控制与缩放交互，并全量对接自有服务端 `sumiger.me`。

> **致谢与来源声明**：本项目基于并借鉴了原作者 **[HloongDev/Lumedesktop](https://github.com/HloongDev/Lumedesktop)**（Lume Desktop 1.2.0，AGPL-3.0）的开源客户端源码进行二次开发与个性化改造。谨向原 Lume 作者致谢。依据原仓库的商标与许可说明，本衍生版本已完整更名为 **FakeM**、更换为独立的原创图标，并将服务端地址全部迁移至自有域名。

## 主要特性与定制改动

- **macOS 视觉主题（自动跟随深浅色）**：实时跟随 Windows 深色/浅色系统主题，提供 macOS Sequoia 风格冷灰/深石墨侧边栏、分组卡片细描边、Apple 蓝高亮及暗黑模式输入框适配。
- **Windows 窗口逻辑 + macOS 动效**：
  - 设置主窗口与弹窗均采用 Windows 标准右上角 `─` / `□` / `×` 控制按钮，恢复双击标题栏最大化/还原、原生系统菜单与 8 向边框缩放手感；
  - 保留并启用 macOS 风格窗口最小化/展开动效与 Dock 缩放动画。
- **macOS 风格桌面默认预设与圆角图标底座**：
  - 默认开启磨砂玻璃 Dock（隐藏 Windows 开始图标）；
  - 默认开启纯净顶部菜单栏（隐藏多余快捷入口）；
  - 自动隐藏 Windows 原生任务栏；
  - Dock、启动台与桌面整理面板自动为不规则 Windows 图标套用 macOS Sequoia 风格圆角亮面底座（同时保留原本已是圆角矩形的图标不重复嵌套）。
- **独立品牌与自有服务端**：可执行文件为 `FakeM.exe`，使用原创图标 `fakem.ico`，独立数据目录位于 `%LOCALAPPDATA%\FakeM`，全部在线接口指向 `sumiger.me`。

## 自有服务端接口（`sumiger.me`）

所有在线能力均指向 `sumiger.me` 旗下域名（不连接原 `lumedesktop.com`）：

| 服务 | 域名 / 地址 |
| --- | --- |
| OAuth / 鉴权与会员接口 | `https://auth.sumiger.me`（回调协议 `fakem://login`） |
| 账号、设备会话与壁纸互动 API | `https://account.sumiger.me` |
| 壁纸库、鼠标包与灵动岛消息静态站 | `https://sumiger.me/fakem/...`（兼容 `static.sumiger.me`） |
| 会员加速边缘节点 | `https://vip-static.sumiger.me` |
| 软件更新清单 | `https://sumiger.me/updates.json` |

## 本地构建

准备好[构建环境](BUILDING.md)（Visual Studio 2022 Build Tools + CMake + Ninja + PowerShell 7 + Node.js）后，在源码根目录运行：

```powershell
# 编译 FakeM.exe 与配套原生组件
.\Build.cmd
```

输出位于 `build-artifacts\native-rebuild\settings-shell\FakeM.exe`。个性化玻璃材质目前仅支持 **Windows 11 25H2 及之后版本**。

## 许可

- 原上游代码：Copyright (C) 2026 Lume 作者（[HloongDev/Lumedesktop](https://github.com/HloongDev/Lumedesktop)）
- 本仓库中由原 Lume 作者与 FakeM 修改者编写的代码均按 [GNU Affero General Public License 第 3 版（AGPL-3.0）](LICENSE) 发布。
- 第三方组件保留各自的许可，详见 [THIRD-PARTY.md](THIRD-PARTY.md)。
