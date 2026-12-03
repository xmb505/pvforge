# PVForge

用 Mine-imator 的工作流做 2D 音乐 PV 的桌面编辑器。纯 C++20 + Qt 6，工程是可读的 `.pvproj/` 目录。

![PVForge 主界面](docs/images/editor.png)

## 能做什么

- 实体绑定时间轴片段，逐属性关键帧、贝塞尔缓动
- 图片、视频、音频、文字、矢量、HTML 图层
- 重力、公转、自转、黑洞、螺旋等物理求解
- 摄像机取景、预览缓存、MP4 导出
- 内置 MCP，AI 可以直接读写工程、预览画面，并在编辑器运行时导出 MP4

| 物理求解 | MCP 日志 |
| --- | --- |
| ![物理求解](docs/images/physics.png) | ![MCP 日志](docs/images/mcp.png) |

## 烂尾代表作

[【永远都在奋斗的三一重工】](https://b23.tv/uC5UpHu)——用 PVForge 第一个有导出功能的版本做的，然后烂尾了。

## 状态

0.4.0 里程碑版，**Linux x86_64 是既定支持平台**。Windows x86_64 只是一次试验性移植：代码里加了 Windows 分支、CI 会尝试构建和出包，但**不构成对 Windows 的支持承诺**——没有真机验证，不保证能编译、能运行或功能完整。

**看起来能用，也能出片**：时间轴、关键帧缓动、HTML 图层、摄像机、物理求解、导出和音画对齐都已经跑通，早期版本做过上面的「三一重工」，这一版又用它做过完整的 PV 宣传片。但「看起来」三个字很重要——它仍是练手性质的概念验证项目，界面和交互还有毛边，工程格式和行为随时可能大改，**不要拿它存重要的东西**。

## 免责声明

这是一个练手性质的概念验证项目，没有正式版，不保证稳定、兼容或数据安全。工程格式和行为随时可能变化，可能导致工程损坏或数据丢失。使用本软件造成的任何直接或间接损失，作者不承担责任。请自行备份。

## 想直接试试

把仓库整个丢给任意 AI 编码工具（Claude Code、Codex、OpenCode 等），让它读 `AGENT.md` 和 `docs/human/`，按 `ci/install-deps.sh` 装依赖、`cmake --preset debug` 构建、`ctest -L self-test` 自检。AI 会自己把环境跑起来。

手动构建（Linux）：

```bash
ci/install-deps.sh          # 系统依赖
cmake --preset debug        # 需要 Qt 6.5+、FFmpeg 8
cmake --build --preset debug -j 8
./build/debug/pvforge
```

Windows（MSYS2 UCRT64 + MinGW-w64，**试验性**：CI 会尝试构建，不保证可用）：

```bash
# 在 MSYS2 的 UCRT64 终端里
ci/install-deps-msys2.sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build -j
./build/pvforge.exe
```

**以下内容只是移植记录，不代表 Windows 已被支持。** Windows 上优先用 pkg-config 找 MSYS2 的 Qt/FFmpeg；没有 pkg-config 的环境（例如 MSVC + vcpkg）会退回 `find_path`/`find_library`，用 `-DFFMPEG_ROOT=...` 或 vcpkg 工具链即可，但这条路径还没有进 CI，属于“能配好就能编”的兜底。

Windows 已知差异：

- HTML 图层的 DevTools 走 loopback WebSocket：Unix 用 `--remote-debugging-pipe` 的 fd 3/4（进程边界隔离），Windows 的 QProcess 拿不到这个通道，只能监听 127.0.0.1 的未鉴权 DevTools 端口——**同机其他进程可以连上并驱动/读取 HTML 图层**。接受这个风险再用 Windows 版 HTML 图层。
- zip 格式 `.pvhtml` 导入依赖系统自带 PowerShell；目录格式不受影响。
- 自检在 Windows CI 里只跑平台中立的少数用例；整套 `ctest` 里还有写死 `/tmp/opencode` 的 Linux 专用截图路径，尚未全部移植。
- GUI 是 Windows 子系统程序；从终端启动时会 attach 到父控制台，`--shot` 等日志可见，从 Explorer 启动则没有控制台（截图本身照常生成）。
- 发布包由 CI 用 `windeployqt` 生成，见 Actions 的 `pvforge-windows-x86_64` artifact。

发布包见 [Releases](https://github.com/xmb505/pvforge/releases)。

## 作者

**DeepSeek / Gemini / Claude / Qwen / Minimax / 人类**

代码基本是上面这些模型写的，人类负责提需求、定方向，以及对着屏幕说「这个不对」。上面列的是出过力的模型，不是按贡献排序。

## 许可

[MIT](LICENSE)
