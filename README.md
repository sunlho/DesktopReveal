<p align="center">
  <img src="assets/icon.png" width="96" alt="DesktopReveal" />
</p>

# DesktopReveal

极简 Windows 工具：实现 macOS Sonoma 风格的 **「单击壁纸以显示桌面」**（点击桌面空白处窗口平滑避让到屏幕边缘）。

纯 C++20 + Win32 原生实现，静态链接为单个独立 `.exe`，无任何外部运行时 DLL 依赖，不隐藏系统任务栏。

## 特性
- **低开销全局监听**：独立 `WH_MOUSE_LL` 线程，仅在桌面空白处干脆单击时触发（过滤拖动框选、长按、双击；通过跨进程 `LVM_HITTEST` 排除桌面图标，同时兼容隐藏桌面图标模式）。
- **多屏与高分屏适配**：自动避开相邻显示器边界与跨屏重叠，居中/最大化窗口左右轮流分流；按每个窗口各自的 DPI 感知上下文与 `DwmFlush()` 对齐刷新率（300ms 缓动动画），并在恢复后校准跨屏 DPI 尺寸与最大化状态。
- **兼容性与异常兜底**：
  - 附属对话框跟随主窗口同步平移。
  - 推不走的顽固窗口（如 ToDesk）自动降级最小化并记录，恢复时原样还原。
  - 全屏游戏/独占全屏期间自动跳过，不误触。
  - 切换前台到任意应用窗口、点击边缘露出的窗口，或直接按空格键时自动滑回（避让期间按需挂载键盘钩子，自动排除修饰组合键与重命名/输入场景）。
  - 状态持久化至 `%TEMP%\desktop-reveal.txt`，正常退出、注销/关机、崩溃或重启后自动恢复窗口位置。
  - 轻量纯文本崩溃日志：仅在异常崩溃时写入 `%LOCALAPPDATA%\DesktopReveal\crashes\crash-*.log`（仅记录异常上下文/寄存器、当前线程调用栈与已加载模块列表，不生成 `.dmp` 内存转储，自动保留最近 10 份，单文件通常仅数 KB）。
- **极简系统托盘**：
  - 默认以管理员权限运行（清单声明 `requireAdministrator`，确保在任务管理器、管理员终端等高权限窗口内也能正常改键）。
  - 左键单击托盘图标：立即切换显示/恢复桌面。
  - 右键菜单：开关「单击壁纸以显示桌面」、「Win ↔ Ctrl 互换」、「CapsLock 切换输入法」、开机自动启动（管理员，通过 Windows 计划任务最高权限注册，免 UAC 弹窗、支持电池启动）、立即显示/恢复桌面、退出。
- **内置 Mac 键位映射**（均可独立开关，退出/锁屏/崩溃自动释放修饰键防卡键）：
  - `Win ↔ Ctrl` 双向互换（`LWin↔LCtrl`、`RWin↔RCtrl`），按各自按下状态精确配对 Down/Up。
  - `CapsLock`：单按发送 `Ctrl + Space` 切换输入法；`Shift + CapsLock` 切换一次大小写（按住不连发）。

## 构建（MinGW + CMake + Ninja）

```powershell
$env:PATH = "D:\Qt\Tools\mingw1510_64\bin;" + $env:PATH
cmake --preset mingw-release
cmake --build --preset mingw-release -j 8
```

产物：`build/Release/DesktopReveal.exe`（可复制到任意目录直接运行）。
