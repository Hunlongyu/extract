# Inno compatibility / Inno 兼容性

Extract 0.9.1 supports the standard installer layouts in the official archives from 1.2.16 through 7.1.1. All 174 distribution EXEs were extracted and checked against their embedded file checksums. Of these, 165 were complete and nine contained additional external file references. The [per-installer results](data/validation-inno-history.json) record the input SHA-256 and the digest of each extracted file tree.

## 版本与实测结果

范围以 [Inno Setup 官方历史下载页](https://jrsoftware.org/isdl-old.php) 与 [截至 7.1.1 的官方发行记录](https://github.com/jrsoftware/issrc/releases/tag/is-7_1_1) 为准。归档中同一版本的 ANSI、Unicode、x86、x64 和 QuickStart 安装包分别计数。

| 官方安装包系列 | 实测包数 | 完整 | 部分完成 |
| --- | ---: | ---: | ---: |
| 1.2.16、1.3.26 | 2 | 2 | 0 |
| 2.0.19 | 1 | 1 | 0 |
| 3.x | 8 | 8 | 0 |
| 4.x | 29 | 29 | 0 |
| 5.x | 86 | 84 | 2 |
| 6.x | 32 | 25 | 7 |
| 7.x（含官方预览版） | 16 | 16 | 0 |
| 合计 | 174 | 165 | 9 |

逐包比较清单与实际输出，共提取 13,038 个文件、1,790,274,667 字节。每个文件先校验安装包内的 Adler-32、CRC-32、MD5、SHA-1 或 SHA-256，再从磁盘读取计算 SHA-256。逐包记录中的 `treeSha256` 同时覆盖所有输出路径、长度与内容摘要。[逐包验证记录](data/validation-inno-history.json)

173 个归档中的官方 Windows 编译器另行生成了包含已知字节和文件别名的惰性安装包，逐字节复核提取结果。最早的 1.2.16 安装包是 16 位 NE 文件，本机静态提取了其全部 14 个文件，`DEFAULT.ISL` 和 `WIZIMAGE.BMP` 还与官方源码 ZIP 中的原文件逐字节一致。16 位编译器未在本机运行。

## 格式与边界

- 解析器按包内数据标识选取 Win16、早期 Win32、ANSI 或 Unicode 结构。编译器版本可能共用标识，例如 1.2.16 使用 `1.2.10`，5.6.1 使用 `5.5.7`。3.0.4、4.2.4 沿用了上一版标识，按对应的官方记录布局解析并检查表长。
- 早期版本读取 DOS 头中的 loader 指针，后续版本读取 PE 资源。按版本处理元数据分块、逐文件或固实压缩、三代 x86 CALL/JMP 逆变换，以及别名和条件同名文件。
- 官方 7.x 预览版涵盖 `6.7.0`、`7.0.0.1`、`7.0.0.3` 等布局。7.1.1 移除了 `BaseFilename`，主头的 Unicode 字段从 39 个减为 38 个。[官方源码差异](https://github.com/jrsoftware/issrc/compare/is-7_1_0...is-7_1_1)
- 从主安装 EXE 打开原名同目录分卷，支持早期 `setup.1` 和后续 `setup-1.bin`、`setup-1a.bin` 等命名。1.3.26、2.0.19、3.0.7、4.1.8、5.2.0、5.3.9 的官方编译器均已生成三卷样本，通过跨卷逐字节验证。[分卷与缺卷行为](split-volumes.md)
- ANSI 路径结合包内语言、代码页、双字节前导表和 Windows 代码页解码。已用 1.3.26、2.0.19、3.0.7、4.2.4、5.2.0、5.6.1 ANSI / Unicode 的官方引擎生成带有 `测试\中文文件.txt` 的样本，逐字节验证提取结果。早期格式未保存完整的编译器区域信息，非 ASCII 名称可能依赖原编译环境的代码页。
- 已验证范围为带标准 loader 的静态安装包。加密载荷、第三方私改布局、单独的无 loader 数据文件以及归档下限之前的版本不在此范围内。

## 含包外文件的安装包

混合包会提取全部内嵌文件，并把包外条目的原始来源与目标表达式写入报告的 `missingExternalFiles`。清单的 `contentComplete` 为 `false`，实际解压的 `status` 为 `partial`，进程退出码为 299。包外条目仅作记录，程序不会执行安装脚本或请求下载。只有包外条目、没有内嵌文件的安装包返回 50。若已声明的内嵌数据校验失败，当前层仍按损坏处理。

官方 6.2.0–6.2.2 和 6.3.0–6.3.3 各含一条 `{tmp}\ISCrypt.dll` 引用。5.5.3 QuickStart 的 ANSI 与 Unicode 安装包还各含一条从 `{srcexe}` 复制安装器自身的记录。这九个原包均已验证为部分完成，包外条目不计入提取文件数。

## 回归方法

`inno_history` CTest 自带 16 位和 32 位的离线样本，覆盖清单、空文件、包外条目、分卷、错误版本、指针、CRC、摘要和路径穿越。系统 ANSI 代码页为 936 时，还会验证第二个字节为 `0x5c` 的 GBK 汉字。也可提供已下载的官方安装包目录，或用官方命令行编译器 `ISCC.exe` 生成已知内容。无人值守验证 1.3.26 时，将官方 2.0.19 的 `ISCC.exe` 复制到单独的 1.3.26 工具目录中，保留该目录的原版 `ISCmplr.dll` 与模板，可避免 GUI 编译器的模态错误窗口。

```powershell
python tests/inno_history.py --executable out/build/win-x64-release/bin/Extract.exe `
    --work-root out/inno-test --archive-dir C:/fixtures/inno-old --archive-dir C:/fixtures/inno-recent
python tests/inno_history.py --executable out/build/win-x64-release/bin/Extract.exe `
    --work-root out/inno-test --compiler C:/fixtures/InnoSetup/ISCC.exe
```

`tests/inno_integration.py` 可指定 6.x / 7.x 官方编译器验证五种压缩方式、solid 开关、中文和 emoji、动态路径、混合包、加密与损坏输入。较早的 16 组 x86 / x64 专项矩阵见[验证摘要](data/validation-inno-compatibility.json)。试验只运行官方编译器和 Extract，所有输入安装包与载荷均作静态处理。

## quiet-md 0.1.4 x64 安装包

`quiet-md-0.1.4-windows-x64-setup.exe` 使用 Inno Setup 7.1.1。x86 和 x64 版 Extract 均列出并完整提取 4 个文件，共 35,046,461 字节。实际输出的 SHA-256 均与包内位置表一致。使用 `tests/verify-inno.ps1 -Version 7.1.1-quiet-md -Package <安装包> -OutputDirectory <解压结果目录>` 可复核该固定样本。

## Ant Download Manager 重打包样本

`Ant.Download.Manager.Pro.v2.16.7.RePack.by.xetrin.exe`，99,724,306 字节，SHA-256：

```text
ccfa1851400f8ecefb151cbeb1281c8ddc92ad11cdfea10b11f229972ab1d98b
```

该样本仍然返回“不支持”，没有提取成功：

- 标识为 `Inno Setup Setup Data (6.0.0) (u)`，loader 和元数据 CRC 正确。
- 头部不符合官方 6.0.0 Unicode 布局；按标准字段位置读取分卷参数得到 256，而正常样本为 1。
- 位置表长度对应 913 条旧式记录，其中 905 条设置了标准旧布局中的加密位。这是进一步适配前需要确认的证据，不能仅凭标志断言其加密算法与官方完全相同。
- 用户确认没有提供密码。没有尝试执行安装脚本来取得密码，也没有跳过完整性检查冒充成功。

因此新增标准版本支持不能直接解决此重打包。后续需要单独确认修改版头部、载荷加密方式及密钥来源；不能仅放开版本检查或猜测偏移。
