# StageDeck

<p align="center">
  <strong>为 Windows 11 打造的原生 C++20 台前调度（Stage Manager）与光学液态玻璃桌面交互引擎</strong><br/>
  Native C++20 / Win32 / Direct3D 11 / DirectComposition / WGC Stage Manager for Windows 11
</p>

<p align="center">
  <a href="./README.en.md">English</a> ·
  <a href="#核心特性">核心特性</a> ·
  <a href="#安全与防丢窗架构">安全架构</a> ·
  <a href="#快速开始">快速开始</a> ·
  <a href="#从源码构建">从源码构建</a> ·
  <a href="./docs/phase1_contract.md">安全契约</a>
</p>

---

## 简介

**StageDeck** 是一款完全使用原生 **C++20 + Win32 + Direct3D 11 + DirectComposition + Direct2D/DirectWrite + Windows Graphics Capture (WGC)** 编写的 Windows 11 桌面窗口调度与交互增强软件。

它无需任何 Electron/WebView 运行时，将 macOS 风格的**台前调度（Stage Manager）**、**顶部菜单栏与控制中心**、**WWDC25 风格光学液态玻璃（Liquid Glass）**、**底部桌面文件抽屉**与**右侧真透明快捷浮岛**无缝融合到 Windows 11 桌面中，同时通过独立的**双进程看门狗（Watchdog）+ 原子落盘恢复日志（Recovery Journal）**确保任何异常崩溃场景下都不会永久隐藏用户窗口。

---

## 核心特性

### 1. 台前调度与 3D 透视卡片列（Stage Manager）
- **贴边呼出与两段式退场**：支持左/右侧停靠、自动隐藏 / 常驻 / 仅桌面 / 仅热键 4 种模式；鼠标离开平滑执行「3D 倾斜 → 停留缓冲 → 滑出」动画，支持飞行中无跳变打断反向（C0/C1 连续）。
- **实时 WGC 纯 GPU 缩略图**：Windows 11 下直接走 WGC 共享纹理管线，跳过 CPU 回读，支持多层堆叠卡片与独立应用角标。
- **拖拽缩放与合并/拆分**：拖动前台窗口进入侧栏热区时，实时锚点锁定缩小为标准卡片；拖到已有卡片上自动合并为同组，拖到间隙自动新建卡片，反向拖出即可拉上台前或拆分组。
- **零双混交接飞行（Flight Handoff）**：窗口切换时采用 GPU 飞行代理平滑过渡，并自动处理 Chromium 唤醒、LWA 半透明窗口与 ULW 分层窗口。

### 2. 顶部菜单栏与液态玻璃控制中心（TopBar）
- **实时状态与壁纸自适应对比度**：根据桌面壁纸亮度自动切换深/浅色文字；支持焦点应用名即时切换、桌面菜单、系统菜单、媒体控制、输入法、64 位实时网速、CPU/内存/磁盘监控、Wi-Fi、蓝牙、显示器 DDC/CI 亮度、音量/音频设备切换、农历/节气/节假日日历。
- **全套 Apple 级 Direct2D 弹簧微动效**：顶栏滑动液态玻璃悬停胶囊与通用按压涟漪；播放/暂停真几何顶点变形与旋转、上下曲双箭头错峰弹推与竖线撞击回弹；Wi-Fi 雷达波、太阳旋转呼吸、音量声波与静音水平抖动、放大镜斜倾、控制中心双拨杆对滑、台前调度变形、输入法横轴翻转；控制中心实时 3 条音频均衡器、圆形开关徽章弹跳、阻尼滑块，以及菜单蓝色滑动焦点条与日历 2D 滑动高亮（均兼容系统「减弱动画」设置，播完自动休眠）。
- **真透明光学液态玻璃（Liquid Glass）**：高透射光学折射与紧凑支撑超椭圆柔和投影，彻底消除弹窗四周暗色方框边缘，支持实时 WGC 动态壁纸穿透。
- **托盘桥接（TrayBridge）**：将系统托盘图标整合至顶部菜单栏，支持自定义排序、隐藏、一键唤醒与二次确认退出保护。
- **全屏看视频自动隐藏**：检测到全屏（含浏览器视频页内全屏）时自动隐藏顶部栏、侧栏、底部抽屉与右侧浮岛，退出全屏后自动恢复。

### 3. 底部桌面抽屉与右侧真透明浮岛
- **底部桌面文件抽屉（DesktopDrawer）**：台前清空或点击底部胶囊时，以苹果连续超椭圆（Apple Squircle）+ 粘滞弹簧液体半月形动画展开桌面文件网格，支持直接拖拽文件到其他窗口。
- **右侧真透明浮岛（RightDock）**：纯透明背景实时透出动态壁纸，内置「微信快捷缩放侧停」与「隔空传送」文件面板（单点直接复制图片/文件到剪贴板），支持将应用窗口或侧栏卡片拖入热区固定为快捷图标。

---

## 安全与防丢窗架构

窗口隐藏类工具最核心的底线是**绝不丢窗、绝不破坏目标窗口属性**。StageDeck 从阶段 1 起强制遵守 [docs/phase1_contract.md](./docs/phase1_contract.md) 中的安全契约：

- **写前落盘原子日志（Write-Before-Move Journal）**：每次隐藏窗口前先通过 CRC32 校验 + 原子重命名落盘原始坐标、样式与 DPI 信息，失败则中止隐藏。
- **独立看门狗进程（`StageDeckWatchdog.exe`）**：主进程异常退出、挂起或强杀后，看门狗在 `< 2s` 内自动恢复全部被隐藏窗口与系统贴靠设置；同时常驻监听全局紧急救援热键（默认 `Ctrl+Alt+Shift+R`）。
- **无损分层窗口处理**：严格区分普通窗口、LWA 半透明窗口与 ULW 窗口，绝不对 ULW 窗口错误调用 `SetLayeredWindowAttributes`。
- **挂起窗口隔离**：所有跨进程 Win32 窗口调用均通过有界线程池超时隔离，单个无响应窗口不会拖死调度或恢复流程。
- **默认安全演练模式**：直接无参运行 `StageDeck.exe` 默认进入 `dryRun=true`（只追踪不隐藏），必须显式携带 `--enable-hide` 才允许执行窗口隐藏。

---

## 性能表现（Release 实测）

基于隔离桌面端到端基准（`StageDeckPhase8Verify --self-check-isolated`）与 160 Hz 控制器压测（`StageDeckPhase8UnitTests`）：

| 指标 | 实测结果 |
|---|---|
| 160 Hz 控制器 2000 帧 CPU 耗时 | **`0.095 ms`**（约 `0.00005 ms / 帧`） |
| 点击调度最大延迟（`maxClickDispatchMs`） | **`6.92 ms`**（目标 `<= 33 ms`） |
| 飞行动画帧间隔（160 Hz 显示器） | **`6.25 ~ 6.40 ms`** |
| 单帧绘制 CPU 峰值（`maxDrawCpuMs`） | **`0.02 ms`** |
| 空闲 CPU 占用与后台绘制次数 | **`0.00% ~ 0.04%`** / `0` 次 |
| 进程工作集 / 私有提交内存 | **`82.7 MB`** / **`79.9 MB`** |

关键底层优化包括：进程级共享 D3D11/D2D1/DirectComposition GPU 上下文、L3 编译期着色器缓存、WGC 零回读纯 GPU 通路、三次贝塞尔解析导数、弹窗脏矩形/UI 缓存、有界可复用超时线程池与原地 DIB 合成。

---

## 快速开始

### 系统要求
- **操作系统**：Windows 11（64 位，推荐 22H2 及以上）
- **显卡**：支持 Direct3D 11 / DirectComposition 的任意核显或独显

### 方式一：下载绿色便携包（推荐）
1. 前往 [Releases](../../releases) 下载最新的 `StageDeck-v1.0.0-win64-portable.zip` 并解压。
2. （可选）编辑 `要接管的程序.txt`：默认 `*` 表示接管全部普通桌面窗口，也可按行填写指定 `.exe` 名称（如 `msedge.exe`、`notepad.exe`）。
3. 双击 **`启动StageDeck.bat`** 即可运行；或直接为 `StageDeck.exe` 创建快捷方式并传入参数：
   ```text
   --enable-hide --strip --allow-proc *
   ```

### 方式二：安装到用户目录并开启开机自启
从源码编译后，双击根目录 **`安装StageDeck.bat`**（或执行 `.\tools_install_stagedeck.ps1 -Autostart`），即可免管理员权限安装到 `%LOCALAPPDATA%\Programs\StageDeck` 并配置开始菜单与开机自启快捷方式。卸载可双击 **`卸载StageDeck.bat`**（卸载前会自动执行 `--rescue` 恢复全部窗口）。

### 常用快捷键与命令行开关
| 操作 | 默认方式 |
|---|---|
| 切换侧栏显示 / 暂停台前调度 | `Ctrl+Alt+Shift+S`（可在设置中自定义） |
| 紧急一键恢复所有窗口（看门狗接管） | `Ctrl+Alt+Shift+R` |
| 命令行手动恢复全部窗口 | `StageDeck.exe --rescue` |
| 安全演练模式（只追踪不隐藏） | `StageDeck.exe --strip --dry-run` |

---

## 从源码构建

### 构建环境
- Windows 10/11 SDK（含 C++/WinRT 头文件）
- Visual Studio 2022（Desktop development with C++ / BuildTools，MSVC C++20）
- CMake >= 3.24 + Ninja

### 编译命令
```powershell
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```
也可直接双击根目录 **`重新编译StageDeck.bat`**。全部目标在 MSVC `/W4` 下应保持 **0 警告 / 0 错误**。

### 运行测试
```powershell
# 窗口安全、状态机与恢复日志单元测试（749 恢复测试 + 312 单元测试）
.\build\tests\StageDeckUnitTests.exe

# 布局、动画、飞行、拖拽、顶部栏、性能与全规格回归单元测试
.\build\tests\StageDeckPhase2LayoutTests.exe
.\build\tests\StageDeckPhase4PendingUnitTests.exe
.\build\tests\StageDeckPhase4FlightUnitTests.exe
.\build\tests\StageDeckPhase5DragUnitTests.exe
.\build\tests\StageDeckPhase6TopBarUnitTests.exe
.\build\tests\StageDeckPhase8UnitTests.exe
.\build\tests\StageDeckFullSpecUnitTests.exe

# 隔离桌面端到端自检（仅操作独立测试作业内创建的辅助窗口，不触碰用户真实窗口）
.\build\tests\StageDeckPhase4FlightVerify.exe --self-check-isolated
.\build\tests\StageDeckPhase5DragVerify.exe --self-check-isolated
.\build\tests\StageDeckPhase6TopBarVerify.exe --self-check-isolated
.\build\tests\StageDeckPhase8Verify.exe --self-check-isolated
```

---

## 项目结构

```text
StageDeck/
├── CMakeLists.txt               # 根构建配置（C++20 / MSVC /W4 / Release 优化）
├── src/
│   ├── app/                     # 主进程入口、消息循环与协调器（StageDeckApp）
│   ├── common/                  # 配置 JSON、布局/动效 Token、线程安全日志、UTF-8
│   ├── core/                    # 纯 C++20 状态机与控制器（零 Win32 依赖）
│   ├── visual/                  # D3D11/DComp/HLSL 渲染、WGC 捕获、液态玻璃与系统桥接
│   ├── window/                  # 安全调用线程池、恢复日志、窗口移动、追踪与救援
│   └── watchdog/                # 独立看门狗守护进程（StageDeckWatchdog）
├── tests/                       # 单元测试与隔离桌面自动化验证套件
├── spike/                       # 阶段 0 Win32 / DComp / WGC 原型验证
├── docs/                        # 安全契约、技术设计文档与评审记录
└── tools/                       # 构建与隔离验证辅助脚本
```

---

## 开源协议

本项目基于 [MIT License](./LICENSE) 开源。欢迎提交 Issue 与 Pull Request，参与前请阅读 [CONTRIBUTING.md](./CONTRIBUTING.md)。
