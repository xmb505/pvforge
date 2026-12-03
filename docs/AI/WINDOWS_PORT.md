# Windows 移植尝试（2026-12，不构成支持）

本文件记录这一轮 Windows 移植尝试的范围、实现方式、验证手段和已知限制。**这不算“支持 Windows”，只是“可能可以在 Windows 上编/跑”；没有真机验证，任何结论都可能是错的。**

可信度按 `docs/human/` > 代码 > 本文件：本文件是 AI 整理，写法或结论过时以代码为准。

## 目标与状态

- 尝试目标：Windows 10/11 x86_64，主路径 **MSYS2 UCRT64**（GCC + Qt 6 + FFmpeg + pkg-config；当前 mingw64 仓库缺 qt6-multimedia），`.github/workflows/ci.yml` 的 `windows` job 会尝试构建；**该 job 尚未运行过**。
- 兜底路径：MSVC + vcpkg（`cmake/PvfFfmpeg.cmake` 的 find_path/find_library 分支），未进 CI、未真机验证。
- Linux 功能路径保持不变（行为差异见文末「行为变化」）；本机全量 `ctest` 446/449，3 条失败都是本机 Chrome sandbox/headless 环境问题，其中 2 条在移植前二进制上同样失败、1 条单独跑可通过，详见「验证」。

## 改动分布

| 区域 | 文件 | 说明 |
|---|---|---|
| 构建 | `CMakeLists.txt`、`cmake/PvfFfmpeg.cmake`、各模块 `CMakeLists.txt` | FFmpeg 查找从 pkg-config 硬依赖改为 `Pvf::FFmpeg`（pkg-config → find_path/find_library）；Windows 下 `NOMINMAX`/`WIN32_LEAN_AND_MEAN`/`_USE_MATH_DEFINES`（`_WIN32_WINNT=0x0A00` 由 `Qt6::Platform` 自动提供，不要重复定义）；MSVC `/utf-8`；`pvforge` 只设 WIN32 子系统，入口点由 `Qt6::Core` 自动挂 `Qt6::EntryPointPrivate`（**手写 `Qt6::EntryPoint` 会 configure 失败，该 target 不存在**） |
| CI | `.github/workflows/ci.yml`、`ci/install-deps-msys2.sh`、`.gitattributes` | 新增 Windows job：Debug 构建 + 平台中立自检、Release 构建 + `windeployqt` 打包 artifact；`.sh/.yml` 强制 LF |
| MCP 桥 | `src/mcp/main.cpp`、`src/mcp/StdioBridge.cpp`、`src/mcp2/EndpointFile.cpp` | Windows stdio 用 `_beginthreadex` 读线程 + 队列投递到主线程（不用 `std::thread`，避免依赖 MinGW 线程模型）；二进制 stdin/stdout；`SetConsoleCtrlHandler`；端点 pid 存活改用 `OpenProcess`/`GetExitCodeProcess`；Windows 文件检查改为拒绝符号链接/重解析点，不检查 ACL |
| 系统信息 | `src/app/SystemInfo.cpp` | CPU 型号/核心数（注册表 + `GetLogicalProcessorInformationEx`，跨处理器组）、内存（`GlobalMemoryStatusEx`）、显卡（显示类注册表）、桌面会话（`SESSIONNAME`） |
| 性能统计 | `src/perf/SystemStats.cpp`、`src/perf/CMakeLists.txt` | `GetProcessTimes`/`GetProcessMemoryInfo`/`GetProcessIoCounters`/Toolhelp 线程数；load 用 `GetSystemTimes` 忙碌率 × 核数并做 1/5/15 分钟 EMA；cache 扫描与 Linux 共用，`psapi` 仅在 WIN32 链接 |
| HTML/Chrome | `src/htmlcommon/HtmlBrowser.cpp`、`src/htmlcommon/HtmlBrowser.h` | Windows 探测 `chrome.exe`/`msedge.exe` + Program Files/LOCALAPPDATA + App Paths 注册表；版本号统一改用 CDP `Browser.getVersion`（不再跑 `--version` 子进程）；Windows 用 `taskkill /T /F` 清理进程树；DevTools 在 Windows 走既有 loopback WebSocket（Unix 仍用 fd 3/4 管道） |
| 素材 | `src/assets/Pvhtml.cpp`、`src/assets/Pvhtml.h`、`src/assets/tests/TestAssets.cpp` | zip 导入双后端：Unix `unzip`，Windows PowerShell（`System.IO.Compression` 列表，条目名 base64 传输；`Expand-Archive` 解包）；校验逻辑共用 |
| 其他 | `src/app/ExportDialog.cpp`、`src/common/ConsoleProcess.h` | VAAPI 编码器只在 Linux 的 UI 中出现；Windows 下 git/taskkill/PowerShell 等控制台子进程统一 `CREATE_NO_WINDOW`，避免 GUI 程序闪黑框 |
| 安全护栏 | `src/mcp2/AssetTools.cpp` | 敏感路径增加 Windows 系统目录（`%SystemRoot%`、Program Files、ProgramData、AppData），项目内判断在 Windows 大小写不敏感 |

## 验证

- Linux：`cmake --preset debug && cmake --build ... && ctest`。2026-12-03 从零构建后全量 449 项里 446 通过（`-j 6`，`PVFORGE_CHROME_NO_SANDBOX=1`）；失败的 `pvf.html-vars-test`（Chrome 下超时）、`html2.chromeExecutableOverride`（帧截图断言）、`next.media_services`（并发下 Chrome 子进程崩溃）都属于本机 `/opt/google/chrome/chrome-sandbox` 权限不对 + headless 负载问题：前两条在**移植前二进制**上同样失败，`next.media_services` 单独跑可通过。Linux CI 的 Chrome 安装正常、串行度更低，不需要该变量。
- Windows 目标交叉语法检查（Linux 主机即可）：`tools/windows-syntax-check.sh fetch` 一次下载依赖，之后 `tools/windows-syntax-check.sh` 对 `src/**/*.cpp`（含测试）做 `zig clang -target x86_64-unknown-windows-gnu -fsyntax-only`；缓存默认在仓库 `.cache/pvforge-wincheck/`（gitignore）。2026-12-03 全量 252/252 通过。**这是跨编译器语法预检，不是构建、链接或运行，也不能替代 CI。**
- Windows CI：MSYS2 job 构建 Debug（`pvforge`/`pvforge-mcp`/`pvforge-tests`/`pvf_assets_tests`）和 Release，跑 `pvf.self-test`、`pvf.solver-convert-test`、`pvf.mcp-bridge-test` 以及 `assets.pvhtmlZipImport`/`assets.pvhtmlDirectoryImport`，用 `windeployqt` + `ldd` 出 artifact，检查 `platforms/qwindows.dll`、`sqldrivers/qsqlite.dll` 存在，并对交付包跑 `pvforge-mcp --version` 与 `ldd | not found`。**该 job 已跑通**（2026-12-04 首次运行，产出 `pvforge-windows-x86_64` artifact）。注意：同一 workflow 的 Linux Debug job 仍会偶发失败，原因是 `pvf.html-vars-test` / `html2.*` 在真实 Chrome 下会随机卡住（移植前的二进制同样能复现），与本移植无关；Windows job 本身是绿的。

## 行为变化（Linux 侧也要知道）

- `HtmlBrowser` 不再启动 `chrome --version` 子进程，版本号改为连接成功后从 CDP `Browser.getVersion` 取。`chromeVersion()` 的字符串格式从 `Google Chrome 141.x` 变成 `Chrome/141.x`（`HeadlessChrome/...`），因此所有 HTML 帧缓存 key 会在升级后一次性失效、重新渲染。Windows 上 Chrome 的 `--version` 不可靠，这是统一两条平台路径的代价。
- `ExportDialog` 的 VAAPI 选项只在 Linux 出现；Windows/macOS 只剩 libx264。
- git 在 Windows 分支通过 `QStandardPaths::findExecutable` 解析成绝对路径（避免 CreateProcess 先搜当前目录），并且所有控制台子进程不再弹黑框。

## 已知限制 / 未验证

- **没有真 Windows 运行时验证**：本机只有 Linux；Windows 分支靠交叉语法检查 + CI 构建兜底，真机冒烟仍待做（尤其 PowerShell zip 导入、App Paths 探测、taskkill、QSettings 注册表读取）。CI 只跑了 5 个平台中立用例，不代表功能可用。
- **MSVC 未验证**：CI 只跑 MinGW；MSVC 路径依赖 `cmake/PvfFfmpeg.cmake` 的 fallback 和 `/utf-8`。
- **HTML 安全模型降级**：Windows 的 DevTools 是 loopback WebSocket，无鉴权；Unix 的 fd 3/4 边界在 Windows 不存在。
- **测试未整体移植**：很多自检把截图写死到 `/tmp/opencode`，依赖 POSIX 权限位/符号链接/`.sh` 假 git；Windows CI 只跑平台中立用例。要全量跑 Windows 测试需先把这些用例平台化。
- **GUI 子系统控制台**：从终端启动时 `AttachConsole(ATTACH_PARENT_PROCESS)` 会接上父控制台，`--shot` 等日志可见；从 Explorer 启动没有控制台（截图本身照常生成）。
- **git 查找**：Windows 分支用 `QStandardPaths::findExecutable("git")` 解析绝对路径再启动，避免 CreateProcess 先搜当前目录；控制台子进程统一 `CREATE_NO_WINDOW`（`src/common/ConsoleProcess.h`）。
- **QSettings 位置不同**：Windows 落 `HKCU\Software\PVForge\PVForge`，Linux 落 INI；没有做配置迁移。
- **Git**：Windows 需要 PATH 里有 `git.exe`（Git for Windows）；`/dev/null` 配置在 Git for Windows 上按“不存在的路径”处理，未在真机确认。

## 后续建议

1. 在真 Windows 机器上做一次冒烟：打开工程、HTML 图层渲染、导出 MP4（中文路径）、MCP 连接、zip 版 pvhtml 导入。
2. 若要让 Windows 测试也有覆盖，把 `/tmp/opencode` 截图路径改成 `QDir::tempPath()`，并给 symlink/permission 用例加 `Q_OS_WIN` 跳过。
3. 评估 Windows DevTools 的命名管道方案（Chrome 在 Windows 用 stdin/stdout 作为调试管道），以恢复 Unix 级别的隔离。
