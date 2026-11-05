# 构建与开发

更新日期：2026-10-15。适用于 v0.9.0。

## 工具链与构建

自有代码使用 C++20，基础库使用 C17 编译。支持 Windows x86、x64、ARM64 构建预设，默认 x64，使用 MSVC、Windows SDK、CMake 3.25+ 和 Ninja；MSI 开发测试要求 PowerShell 7（`pwsh`），Inno 测试另需 Python 3.10+ 与官方 ISCC。CRT 和基础库静态链接，发布程序不依赖这些开发工具。

在仓库根目录执行：

```powershell
.\scripts\build.ps1 -Configuration Debug -Test
.\scripts\build.ps1 -Configuration Release -Test -Install
```

脚本通过 `vswhere -prerelease` 发现包含目标架构 C++ 工具的 Visual Studio，以 `vcvarsall.bat` 初始化当前进程环境，优先使用 Visual Studio 的 CMake/Ninja。它不会修改用户或系统环境变量，也不固定 MSVC 版本目录。`-Architecture x86|x64|arm64` 选择架构，各架构使用独立的构建及安装目录，配置时核对编译器的真实架构。`-Test` 运行 CTest 并写入 `test-results.xml`；`-Install` 生成便携目录。ARM64 交叉编译需安装 MSVC ARM64 工具和 Windows SDK，使用 `-WithoutTests`，不在 x64 主机上运行 ARM64 测试。需要重建错误的 CMake 缓存时加 `-Fresh`；不要在未初始化 MSVC 的终端直接用预设重配已有缓存。详见 [发布流程](release.md)。

链接保留 `/guard:cf`，并使用 `/INCREMENTAL:NO` 完整生成 CFG 目标表。本机 MSVC 预览工具链曾在增量链接后遗漏 CAB 析构跳板，触发 `0xC0000409 / FAST_FAIL_GUARD_ICALL_CHECK_FAILURE`；完整链接后同一回归包恢复预期的 299 部分完成，不关闭 CFG 来绕过检查。

`-CleanFirst` 先清理目标文件再完整构建，适用于修复过依赖跟踪的旧缓存。部分中文 MSVC/CMake 组合会把 `/showIncludes` 的 UTF-8 前缀误转成乱码；项目只纠正已观察到的错误前缀，防止 Ninja 漏记公共头文件依赖。正常语言探测结果不变。此次修复后，旧缓存首次使用 `-CleanFirst`，必要时同时使用 `-Fresh`。

NSIS 测试使用官方 `makensis.exe` 生成惰性包，参数示例：

```powershell
.\scripts\build.ps1 -Configuration Debug -Test -NsisCompiler 'D:\Tools\NSIS\Bin\makensis.exe'
```

此参数存入 `EXTRACT_NSIS_COMPILER` CMake 缓存；未指定时测试查找 `Program Files (x86)/NSIS/Bin/makensis.exe`。缺少编译器时对应 CTest 标记 skipped，不代表格式回归通过。编译器与测试样本不随产品分发。

归档测试另外使用已核对来源的官方 LZMA SDK `7zr.exe`，生成已知内容的 7z 和 SFX 数据。通过 `-SevenZipTestTool` 设置 `EXTRACT_7Z_TEST_TOOL` 后添加 `archive_integration`；未提供时该项不注册，不能算完整归档回归。当前工具齐备时共 15 项 CTest，包含 CAB/Burn、日志、大包、进度、工作进程、更新包、MSIX、分卷及精简布局回归：

```powershell
.\scripts\build.ps1 -Configuration Release -Test -Install `
    -NsisCompiler 'D:\Tools\NSIS\Bin\makensis.exe' `
    -SevenZipTestTool 'D:\Tools\lzma2603\bin\x64\7zr.exe'
```

已初始化 MSVC 环境时也可手动运行：

```powershell
cmake --preset win-x64-release
cmake --build --preset win-x64-release --parallel
ctest --test-dir out/build/win-x64-release --output-on-failure
cmake --install out/build/win-x64-release
```

Inno 测试默认寻找 `Program Files (x86)/Inno Setup 6/ISCC.exe`，也可在配置时指定：

```powershell
cmake --preset win-x64-release -DEXTRACT_INNO_COMPILER="D:/Tools/InnoSetup/ISCC.exe"
python tests/inno_integration.py --executable out/build/win-x64-release/bin/Extract.exe `
    --work-root out/inno-tests --compiler "D:/Tools/InnoSetup/ISCC.exe"
```

没有 Python 时 CMake 不添加 Python 格式测试；没有 ISCC 或 makensis 时相应测试以 77 标记为跳过，嵌套测试需要两者。跳过不等于通过。完整验收可分别指定官方 6.2.2、6.5.0、6.5.4、6.6.1、6.7.3、7.1.0 编译器，后者自动生成 x86/x64 两种安装器。测试不会下载或安装编译器，也不会运行生成的安装器；版本适配细节见 [Inno 兼容性说明](inno-compatibility.md)。

| 路径 | 用途 |
| --- | --- |
| `out/build/win-x64-debug/bin/Extract.exe` | Debug 程序 |
| `out/build/win-x64-release/bin/Extract.exe` | Release 程序 |
| `out/dist/win-x64-release/` | 便携程序、说明与文档 |
| `out/build/<预设>/compile_commands.json` | 编译数据库 |
| `out/build/<预设>/test-fixtures/<随机编号>/` | 自制 MSI 和测试结果 |
| `out/build/<预设>/inno-fixtures/<随机编号>/` | 默认 Inno 测试包、输出与 `validation.json` |
| `out/samples/` | 手动验证的真实样本，不进入 Git |

## 使用与退出码

v0.8.1 增加 [工作进程、取消和超时](worker-cancellation.md)、[Velopack/Squirrel 完整包](update-packages.md)和 [MSIX/APPX/Bundle](msix-appx.md)，当时 CTest 共 14 项；本地开发版增加[精简布局](compact-layout.md)回归后共 15 项。`update_package_integration` 使用 Python 生成无入口点的惰性 PE/ZIP，不联网、不执行样本；官方固定摘要样本另做可选本地验证。

`msix_integration` 查找 Windows SDK 最新版本目录中的 `x64/MakeAppx.exe`，生成已知内容的单包、资源包和 Bundle；用 Python 独立 ZIP 读取及打包前内容核对提取结果，并运行损坏、缺失、路径与哈希反例。缺少 SDK 打包器返回 77，发布工作流要求 15 项均通过且无跳过。MakeAppx 仅为测试工具，不链接或附带到产品，不运行包内程序。

GUI 子系统程序不创建控制台。Explorer 拖拽会把路径作为启动参数传入；终端场景复用父控制台或重定向输出。命令行自动化必须等待程序退出。

```powershell
$process = Start-Process .\out\dist\win-x64-release\Extract.exe `
    -ArgumentList '--quiet "D:\Downloads\app.msi"' `
    -WindowStyle Hidden -Wait -PassThru
$process.ExitCode
```

| 命令 | 行为 |
| --- | --- |
| `<安装包路径...>` | 顺序处理，输出在源文件旁，结束后提交通知 |
| `--output <父目录> <安装包路径...>` | 使用已存在的本地父目录 |
| `--layout compact\|original <安装包路径...>` | 默认 compact 精简布局；original 保留原有逻辑目录与嵌套输出。无值、重复或未知值返回 160 |
| `--list <一个安装包>` | 输出 JSON 清单和详细过程日志，不生成提取结果或 jobs 任务摘要；Inno 检查元数据，NSIS 检查包 CRC 并解码载荷计算大小，Solid 使用自动清理的磁盘缓存；不声称完成逐文件哈希核对 |
| `--quiet <安装包路径...>` | 提取及记录日志，但不注册/发送通知 |
| `--timeout <秒> <安装包路径...>` | 每个输入包的总处理时限；默认 0，不限时；到期停止当前输入并继续批次 |
| `--cancel <任务 GUID>` / `--cancel-last` | 取消指定/最近任务，停止当前输入及未开始的批次项目 |
| `--open-last-result` | 打开最近任务保存的结果目录 |
| `--repair-notifications` | 将当前用户通知注册更新到本 EXE 的路径 |
| `--unregister-notifications` | 清理本程序快捷方式、协议与 AUMID 注册和通知历史，保留任务记录 |
| `--help` / `--version` | 输出使用说明 / 版本 |

`--` 之后的参数只按文件路径处理。`--list` 不接受多文件或 `--output`；它始终列出原始逻辑路径，`requestedLayout` 记录所选布局，精简后的路径须以提取报告为准。独立 ZIP/7z 和 MSIX/APPX 不整理目录。`layout_integration` 使用官方 NSIS 编译器生成惰性样本，验证精简/原始布局、嵌套与架构、歧义回退、脚本报告、取消和强制终止清理。

| 退出码 | 含义 |
| --- | --- |
| 0 | 本次操作成功 |
| 5 | 拒绝不安全路径或非法通知任务参数 |
| 13 | 数据/表关系/压缩流/内容校验异常 |
| 30 | 文件、目录、任务记录等 I/O 失败；具体系统错误见日志 |
| 50 | 当前结构不支持 |
| 160 | 启动参数无效；无参数启动也返回此值并提示拖入文件 |
| 223 | 达到具体格式的元数据、解码、地址空间或递归保护边界；不是统一体积或文件数限制 |
| 299 | 批次成功与失败混合，必需载荷动态路径，或识别出的内层包不支持/损坏/超限等部分完成结果；已识别卸载器的路径问题不计入 |
| 574 | 内部异常 |
| 1067 | 工作进程异常退出，具体系统退出码记录在摘要与日志 |
| 1223 | 用户取消批次；已提交的输出保留 |
| 1460 | 单包超过指定时限 |

全部失败的批次返回首个失败类型。解包后通知或最终日志写入失败不推翻已提交的解包结果。

## 源码与验证

| 模块 | 内容 |
| --- | --- |
| `src/app/main.cpp` | 宽字符参数、逐文件任务、批次状态 |
| `src/core/types.*` | 文件清单、预算、错误与 JSON 报告 |
| `src/core/package.*` | 格式入口、共享同名与前缀冲突规划 |
| `src/core/layout.*` | 根据全部提取层规划精简目录、复制复核、映射报告和脚本记录 |
| `src/formats/msi.*` | 只读数据库、表关联、目录与媒体规划 |
| `src/formats/cab.*` | 独立标准 CAB、PE 附加区 CAB、共享路径规划 |
| `src/formats/burn.*` | Burn 版本 2、XML 清单、容器和载荷映射、外置来源与哈希 |
| `src/formats/pe.*` | PE32/PE32+ 资源目录定位与边界检查 |
| `src/formats/inno.*` | 精确数据版本、文件表、固实块、路径表达式与包内摘要校验 |
| `src/formats/nsis.*` | PE 附加区、包 CRC、块/指令/语言/字符串表、基本块路径传播、Solid 缓存 |
| `src/formats/archive.*` | ZIP/ZIP64 自研解析、7z C 基础层适配、SFX 附加区、CRC 校验与磁盘缓存 |
| `src/formats/msix.*` | MSIX/APPX 清单、OPC 路径、块哈希、Bundle 身份及架构/资源映射 |
| `src/codecs/cab.*` | CAB 卷链预检、跨卷清单、FDI 受控回调、内容校验 |
| `src/codecs/stream.*` | 有界 LZMA/LZMA2/Deflate/bzip2 解码 |
| `src/codecs/nsis_bzip.*` | 隔离 NSIS bzip2 修改格式与标准 bzip2 的 C 接口 |
| `src/io/input.*` | 只读输入映射与有界小端读取 |
| `src/io/output.*` | 输出路径、独立临时目录、提交和清理 |
| `src/platform/files.*` | Win32 句柄、路径规则、SHA-1/SHA-256/SHA-384/SHA-512、同目录句柄重命名 |
| `src/platform/jobs.*` | 本地任务摘要与打开结果 |
| `tests/jobs_integration.py` | 多进程并发解压，验证 `latest.txt` 的完整记录、旧读取句柄、短暂占用重试及逐文件摘要；可重复指定 `--package` 使用真实安装包 |
| `src/platform/log.*` | 原生 UTF-8 日志、步骤上下文、大小轮转、保留策略及 AppData 回退 |
| `src/platform/notifications.*` | AUMID、快捷方式、协议激活、原生 Toast |
| `src/core/progress.*` | 按线程绑定的可选进度观察器、阶段隔离、实际字节计数 |
| `tests/progress_probe.cpp`、`tests/progress_integration.py` | 真实 ZIP/CAB 提取进度、嵌套总量隔离、观察器失败及损坏输入 |
| `tests/integration.ps1` | 生成无安装动作的 MSI，自制载荷与异常变体验证 |
| `tests/cab_burn_integration.py` | 已知内容 CAB/Burn、签名偏移、v3/v4 命名空间、外置/在线和损坏反例 |
| `tests/verify-burn.py` | 官方 Burn 样本、清单独立映射和载荷摘要、内层 MSI 与累计输出复核 |
| `tests/inno_integration.py` | 官方 ISCC 生成已知文件包，压缩/条件/版本与异常变体验证 |
| `tests/nsis_integration.py` | 官方 makensis 生成已知文件包，三种压缩/Solid/变量/冲突/CRC/异常变体 |
| `src/core/tree.*` | 内嵌 MSI/Inno/NSIS 展开、共享预算、去重、部分完成与报告 |
| `tests/nested_integration.py` | 官方 NSIS/Inno 惰性嵌套包、普通 EXE、不支持/损坏/动态路径、去重和深度/文件/字节/包数上限 |
| `tests/archive_integration.py` | 已知 ZIP/7z/SFX、ZIP64/描述符/Unicode、损坏与路径反例、NSIS 内嵌归档 |
| `tests/msix_integration.py` | 官方 MakeAppx 惰性包、Bundle、独立文件比较、块校验/清单/路径/成员关系反例 |
| `tests/verify-installers.py` | 逐个检查指定目录安装包，逐文件摘要复核，并用官方 7zr 与独立 Inno 表读取核验载荷 |
| `tests/verify-nsis.py` | 用户 XnView 外壳逐字节对照，内层 1080 文件与独立读取的 Inno 位置表摘要比较 |
| `tests/path_tests.cpp` | 路径规则、目录共享锁、失败清理与短暂占用后的提交 |
| `tests/log_probe.cpp`、`tests/log_integration.py` | 独立日志探针、轮转与清理、权限回退、并发隔离、真实提取失败诊断 |
| `tests/notification_activation.cpp` | 手动协议冷启动探针 |
| `tests/verify-putty.ps1` | 真实 PuTTY 样本和官方摘要对照 |
| `tests/verify-inno.ps1` | 官方 Inno 安装包、quiet-md 样本及已提取文件校验，可与生产方源码文件对照 |
| `tests/inno_history.py` | 离线生成 16/32 位旧布局，检查内嵌、分卷、混合包与损坏输入。可指定历史官方编译器生成已知内容，或用 `--archive-dir` 复核归档安装包 |
| `tests/verify-textify.ps1` | 用户 Textify 样本与独立读取的包内 SHA-1 基准 |

`volume_integration` 使用官方 ISCC 与 MakeCab 生成跨卷载荷，覆盖缺卷、错卷、损坏、卷链及 MSI Media 反例；`tests/make_spanned_msi.ps1` 仅构建惰性 MSI 数据库。可用 `--compiler` 切换 Inno 编译器、`--only inno|cab` 运行专项，具体见 [分卷说明](split-volumes.md)。

自动测试使用系统 `makecab.exe` 和 Windows Installer COM 接口生成开发样本；它们不是产品的外部解包依赖。每轮使用独立目录，不执行安装器或输出文件。测试保留结果以便检查，生成物不进入 Git。

通知探针不纳入普通 CTest，因为它需要当前用户已注册协议。手动验证：

```powershell
cmake --build out/build/win-x64-release --target notification_activation_probe
Start-Process .\out\dist\win-x64-release\Extract.exe `
    -ArgumentList '--repair-notifications' -WindowStyle Hidden -Wait
.\out\build\win-x64-release\notification_activation_probe.exe
```

探针通过 Windows Shell 启动已退出的程序，核对固定帮助协议成功及非法任务 ID 拒绝。它不等于实际点击通知的视觉验收。

各格式真实样本验证方法与当前限制见 [Inno 兼容性说明](inno-compatibility.md) 与 [文档总览](README.md)。在干净 Windows 10/11、真实 Explorer 拖拽及通知横幅点击上的人工验收仍需补充。

阶段划分、进度精度及通知更新行为见[解包进度通知](progress-notifications.md)。
