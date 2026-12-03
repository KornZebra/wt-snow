<p align="center">
  <img src="docs/icon-128.png" width="96" height="96" alt="WT Snow" />
</p>

<h1 align="center">WT Snow</h1>

<p align="center">
  <b>给 Windows Terminal 的悬浮雪花覆盖层</b><br>
  不置顶 · 不抢焦点 · 鼠标穿透 · 逐像素抗锯齿
</p>

<p align="center">
  <a href="https://github.com/KornZebra/wt-snow/releases/latest"><img src="https://img.shields.io/github/v/release/KornZebra/wt-snow?style=for-the-badge&logo=github&label=release&labelColor=161b22&color=2ea043" alt="release"></a>
  <a href="https://github.com/KornZebra/wt-snow/releases"><img src="https://img.shields.io/github/downloads/KornZebra/wt-snow/total?style=for-the-badge&logo=github&label=downloads&labelColor=161b22&color=2ea043" alt="downloads"></a>
  <a href="https://github.com/KornZebra/wt-snow/stargazers"><img src="https://img.shields.io/github/stars/KornZebra/wt-snow?style=for-the-badge&logo=github&labelColor=161b22&color=e3b341" alt="stars"></a>
  <a href="https://github.com/KornZebra/wt-snow/commits/master"><img src="https://img.shields.io/github/last-commit/KornZebra/wt-snow?style=for-the-badge&logo=git&labelColor=161b22" alt="last commit"></a>
</p>

<p align="center">
  <img src="https://img.shields.io/badge/Windows_10_%7C_11-0078D6?style=for-the-badge" alt="Windows 10 / 11">
  <img src="https://img.shields.io/badge/C%2B%2B17-00599C?style=for-the-badge&logo=cplusplus&logoColor=white" alt="C++17">
  <img src="https://img.shields.io/badge/MSVC-v143-5C2D91?style=for-the-badge" alt="MSVC v143">
  <img src="https://img.shields.io/badge/Dear_ImGui-1.90.9-6C3FC5?style=for-the-badge" alt="Dear ImGui 1.90.9">
  <img src="https://img.shields.io/badge/Direct3D_11-107C10?style=for-the-badge" alt="Direct3D 11">
  <img src="https://img.shields.io/badge/Win32_API-37546B?style=for-the-badge" alt="Win32 API">
</p>

---

雪花不是画在终端里面，也不是全屏播放器。程序为每个 Windows Terminal 顶层窗口挂一个独立的
`WS_EX_LAYERED` 叠加窗口，Z 序固定插在「该窗口紧邻上层」——终端被别的窗口盖住时，雪花同步被遮挡，
不会出现"全屏飘雪"的违和感。

<p align="center">
  <img src="docs/overlay.jpg" width="760" alt="实机效果">
  <br>
  <sub>实机效果：雪花悬浮在终端之上，鼠标完全穿透，不影响输入与文字选中</sub>
</p>

## 目录

- [功能](#功能) · [编译](#编译) · [使用](#使用) · [设置与排查](#设置与排查) · [已知限制](#已知限制)

---

## 功能

### 雪花覆盖层

- **per-pixel alpha 抗锯齿**：`CreateDIBSection` 32bpp 表面 + 逐像素预乘 alpha，
  经 `UpdateLayeredWindow(ULW_ALPHA)` 提交。边缘按「像素中心到圆心的距离」求解析覆盖率做 1px 羽化，
  外圈再叠一层径向衰减光晕，得到软边圆形而不是硬像素点。
- **鼠标完全穿透**：`WS_EX_TRANSPARENT | WS_EX_NOACTIVATE`，不抢焦点、不影响输入、不拦截文字选择。
- **不置顶**：只用 `HWND_TOP` 插到目标窗口上层，从不使用 `HWND_TOPMOST`，任务栏与其它置顶窗口照常遮住雪花。
- **景深**：半径越大下落越快、亮度越高，近大远小有层次。
- **跟随窗口**：拖动、缩放、最大化、多显示器切换、最小化/还原都会实时跟随，叠加层按显示器边界裁剪。

### 运行时可调参数

| 参数 | 范围 | 说明 |
|---|---|---|
| 粒子数量 | 10 – 800 | 每块终端窗口独立计算 |
| 最小/最大尺寸 | 0.6 – 10.0 px | 半径区间，决定景深跨度 |
| 最低/最高速度 | 2 – 200 px/s | 下落速度区间 |
| 浓度（不透明度） | 0.10 – 1.00 | 整层透明度 |
| 帧率 | 30 – 240 FPS | 默认 60，见下方「帧率与流畅度」 |

调节即时生效，不需要重启，并**在编辑提交的那一刻就落盘**（滑块松手、复选框点击即写入 `HKCU\Software\WtSnowOverlay`）。
因此关闭面板、退出程序、甚至被任务管理器强杀或系统关机，下次启动都会恢复你上次的配置，而不是回到默认值。

### 帧率与流畅度

旧实现用 `SetTimer(33ms)`，受系统默认 15.6ms 定时器分辨率限制，实际间隔在 31/47ms 之间抖动。
现在改用**高精度等待定时器**（`CreateWaitableTimerExW` + `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`），
主循环用 `MsgWaitForMultipleObjects` 同时等「下一帧到期」与「窗口消息」，仍是单线程，不创建工作线程。

一个容易踩的坑：如果每帧固定等待 `1/fps`，渲染耗时会被算进周期，60FPS 目标只能跑出 52FPS。
这里按**下一帧的绝对时刻**装订定时器，只等剩余时间，误差不累积。实测 30FPS 目标跑 30FPS、60 目标跑 60。

代价是 CPU 随帧率线性增长（整幅 32bpp 表面每帧都要上传给 DWM）：

| 场景 | 30 FPS | 60 FPS |
|---|---|---|
| 面板隐藏（纯雪花） | ≈4.2% 单核 | ≈8.9% 单核 |
| 面板打开 | — | ≈14.6% 单核 |

在意省电可以调到 45 左右；想更顺就 90–120。

### 控制面板

- Dear ImGui 1.90.9 + Direct3D 11，**原生 ImGui 主题**（`StyleColorsDark` 默认配色，无自定义外观）。
- 无边框窗口，标题栏与关闭按钮由 ImGui 自绘；拖动标题栏移动窗口，右上角 × 收起面板。
- 面板与覆盖层完全解耦：覆盖层始终走 GDI，D3D 设备不参与雪花渲染。D3D 初始化失败时雪花照常工作。
- 中文字体按 `msyh.ttc → simhei → simsun` 顺序探测，缺失则回退内置字体并把标签切换为英文。

<p align="center">
  <img src="docs/panel.png" width="440" alt="控制面板">
  <br>
  <sub>控制面板：雪花 / 动画 / 热键 / 系统四个分区，参数调整即时生效</sub>
</p>

### 托盘与热键

- 托盘图标为雪人；**左键单击**打开面板，右键菜单：打开主界面 / 开启雪花 / 关闭雪花 / 开机自启动 / 退出程序。
- 关闭面板（× 或 `Ctrl+Alt+F12`）只是隐藏到托盘，**不会退出程序**。退出只能从托盘右键菜单。
- 单实例：重复启动不会产生第二份叠加层，而是唤起已有实例的面板。
- 首次成功注册托盘图标会弹一次气泡提示；若托盘图标不可用且未设置热键，叉号会拒绝隐藏并给出提示，
  避免程序变成「找不回来」的幽灵进程。

| 热键 | 作用 | 可改 |
|---|---|---|
| `F12` | 雪花总开关 | 否 |
| `Ctrl + Alt + F12` | 显示/隐藏控制面板 | **是**（面板内「热键」区可录制任意组合） |

热键写入注册表持久化；注册失败（被其它程序占用）会恢复旧热键并给出红字提示。

### 开机自启

勾选后写入 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`，值为带引号的完整 exe 路径。
每次启动若自启已开启，会把路径刷新一次，程序移动目录后不会指向旧位置。

只写 Run 键并不足以保证开机启动——任务管理器「启动」选项卡里被禁用过的条目，系统会在
`Explorer\StartupApproved\Run` 下留一个 12 字节状态值（首字节 `0x02` 启用 / `0x03` 禁用）。
只要那里标记为禁用，Run 键写得再对也不会被拉起。因此勾选时程序会**同时把该状态显式改写为启用**，
取消勾选时把两者一起清除。写入完成后会立即回读校验，失败会在面板上红字提示。

### DPI 与依赖

- Per-Monitor V2（manifest 优先，运行时 `SetProcessDpiAwarenessContext` 兜底）。
- 静态链接 CRT（`/MT`），运行期只依赖系统 DLL：
  `user32 / gdi32 / shell32 / d3d11 / advapi32 / winmm / imm32 / d3dcompiler_47`。
  不需要 `vcruntime140.dll`，也没有第三方运行时。

---

## 编译

### 环境要求

- Visual Studio 2022（MSVC v143 工具集）
- Windows 10/11 SDK（需要 `rc.exe`，用来编译图标资源）

### 一键编译

在项目根目录打开 **x64 Native Tools Command Prompt**，执行：

```bat
build.bat
```

产出 `wt_snow.exe`。`build.bat` 做的事按顺序是：

1. 校验 `cl.exe` 是否在 PATH
2. `rc /fo app.res app.rc` —— 编译图标与版本资源
3. `cl` 编译 `wt_snow.cpp` + 6 个 ImGui 源文件 + `app.res` 并链接

### 手动编译

```bat
rc /nologo /fo app.res app.rc

cl /nologo /utf-8 /std:c++17 /EHsc /O2 /W3 /MT /DUNICODE /D_UNICODE ^
   /I"third_party\imgui" ^
   wt_snow.cpp ^
   third_party\imgui\imgui.cpp ^
   third_party\imgui\imgui_draw.cpp ^
   third_party\imgui\imgui_tables.cpp ^
   third_party\imgui\imgui_widgets.cpp ^
   third_party\imgui\imgui_impl_win32.cpp ^
   third_party\imgui\imgui_impl_dx11.cpp ^
   app.res ^
   /link /SUBSYSTEM:WINDOWS /OUT:wt_snow.exe /MANIFEST:EMBED ^
   /MANIFESTINPUT:wt_snow.manifest ^
   user32.lib gdi32.lib shell32.lib d3d11.lib dxgi.lib advapi32.lib winmm.lib
```

关键开关：

| 开关 | 原因 |
|---|---|
| `/utf-8` | 源码是 UTF-8，不加会被按 GBK 解析，中文注释直接编译失败 |
| `/MT` | 静态链接 CRT，分发单个 exe 即可 |
| `/MANIFESTINPUT:wt_snow.manifest` | 嵌入 Per-Monitor V2 DPI 声明。**不能用 `#pragma comment(linker,...)` 传**，会报 LNK4229 且清单不生效 |
| `app.res` | 图标与版本资源。漏掉的话 exe 没有雪人图标、属性里也没有版本号 |
| `winmm.lib` | 老系统高精度定时器兜底需要 `timeBeginPeriod` |

### 重新生成图标

`app.ico` 由 `tools/mkico.py` 从 `app.png`（16×16）生成，输出 16/20/24/32/40/48/64 七档尺寸，
放大采用最近邻以保持像素画的硬边：

```bat
python tools\mkico.py app.png app.ico
rc /nologo /fo app.res app.rc
```

---

## 使用

1. 从 [Releases](https://github.com/KornZebra/wt-snow/releases) 下载 `wt_snow.exe`，放到任意目录
2. 直接运行。程序默认**只驻留托盘**，不弹窗口
3. 打开 Windows Terminal，雪花自动出现在终端窗口上
4. 左键点托盘图标（或按 `Ctrl+Alt+F12`）打开控制面板调参
5. `F12` 随时开关雪花；退出用托盘右键菜单

> **Windows 11 用户注意**：新注册的托盘图标默认被放进「隐藏的图标」溢出区。
> 点任务栏右下角的 `^` 把雪人拖到可见区，或在
> 设置 → 个性化 → 任务栏 → 其他系统托盘图标 里打开。这是系统行为，程序侧无法绕过。

---

## 设置与排查

设置位置：`HKCU\Software\WtSnowOverlay`

| 值 | 含义 |
|---|---|
| `Count` / `RadiusMin` / `RadiusMax` / `FallMin` / `FallMax` / `Opacity` / `Fps` | 雪花参数（半径 ×100、速度 ×10、浓度 ×100 存整数） |
| `Enabled` | 雪花总开关 |
| `HotkeyMod` / `HotkeyVk` | 面板热键的修饰键位掩码与虚拟键码 |
| `LastTrayOk` | **诊断用**：1 表示上次托盘注册成功，0 表示失败 |
| `TrayHintShown` | 首次托盘提示是否已显示过 |
| `LastStartAt` | **诊断用**：上次启动的 Unix 时间戳（秒） |
| `StartCount` | **诊断用**：累计启动次数 |

常见问题：

| 现象 | 排查方向 |
|---|---|
| 托盘里找不到图标 | 先看 `LastTrayOk`。为 1 说明注册成功，去溢出区找；为 0 说明 shell 未就绪，重启程序即可（程序本身带重试） |
| 勾了「开机自启动」但开机没启动 | 按顺序查三处：① `HKCU\...\Run\WtSnowOverlay` 是否存在；② `Explorer\StartupApproved\Run` 里同一名字的状态值首字节是否为 `0x02`（`0x03` 表示在任务管理器里被禁用）；③ `LastStartAt` 有无随重启更新——更新了说明程序被拉起过，没生效是运行期问题；没更新说明压根没被拉起 |
| 雪花不出现 | 终端必须是 Windows Terminal（`WindowsTerminal.exe` / `wt.exe`）。cmd、PowerShell 控制台窗口不生效 |
| 关闭面板后以为程序退出了 | 面板只隐藏不退出，从托盘菜单或热键唤回；退出走托盘右键「退出程序」 |
| 高帧率下 CPU 偏高 | 这是整幅表面逐帧上传的固有成本，把帧率降到 45 左右平衡 |

删除整个 `HKCU\Software\WtSnowOverlay` 键即可恢复全部默认值。

---

## 已知限制

- **不按 Tab 隔离**：只绑定整个终端顶层窗口，无法只让某一个 Tab 飘雪（受 WT 渲染架构限制）。
- **仅 Windows Terminal**：按进程映像名匹配，不作用于经典控制台、ConEmu、MobaXterm 等。
- **拖动有延迟**：叠加层跟随是每帧同步，拖动窗口时雪花相对窗口有不超过一帧的滞后。
- **无签名**：exe 未做代码签名，SmartScreen 可能提示未知发布者。

---

## 目录结构

```
wt_snow.cpp            主程序（覆盖层 + ImGui 面板 + 托盘 + 设置持久化）
wt_snow.manifest       Per-Monitor V2 DPI 声明
app.rc / app.ico       图标与版本资源
app.png                图标源图（16x16）
build.bat              一键编译脚本
tools/mkico.py         PNG -> 多尺寸 ICO 生成器（纯标准库）
tools/shot_window.py   窗口截图工具（ctypes GDI + PrintWindow）
docs/                  README 用的大尺寸图标与界面截图
third_party/imgui/     Dear ImGui 1.90.9（MIT）
```

## 第三方组件

`third_party/imgui/` 为 [Dear ImGui](https://github.com/ocornut/imgui) 1.90.9 源码，采用 MIT 协议分发：

```
Copyright (c) 2014-2024 Omar Cornut

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
