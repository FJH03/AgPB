# AgPB 全局硬规则

项目现状、进度与修复记录统一写 [PROGRESS.md](PROGRESS.md)。保留当前行为、必要回归和验收结论，明确未解决与未验证事项。省去已修复问题的排查和失败尝试。工作流只保留可复用的操作和工具，合并重复说明。
新增全局要求按日期追加，冲突以用户最新要求为准。合并或删减已有条款须经用户授权。

路点制作与验收遵循[路点工作流](waypoint-workflow/README.md)。普通模式战斗行为与验证遵循[战斗验证](combat-tests/README.md)。其余入口见[项目文档索引](README.md#文档)。

## 1. 操作规则

- 构建、部署和文件操作在普通 shell 执行。用户已授权必要的普通 shell 操作和游戏插件扩展覆盖。替换被占用的 DLL 前先停服。
- 临时脚本、日志和临时数据放系统 TEMP。待删除的文件只列完整路径交用户处理。Git 只跟踪源码、文档和必要脚本，忽略 `build/`、构建产物和游戏二进制。
- 每次操作前后检查 `git status`。`commit` 和 `rebase` 由用户执行。子代理只使用 `gpt-6.2-sol / ultra`。
- 2026-11-26 补充：专服验收使用现有本地专服目录。临时脚本、日志和临时数据仍放系统 TEMP。
- 2026-11-26 补充：连续、无遮挡的普通平地仍手工布点和连边，核对空间覆盖与图结构，无需逐点、逐边实走。实走集中验证跳跃、梯子、窄口、落差以及受机关、载具或时序影响的通路。
- 2026-12-01 补充：测试可按场景安排同队或敌对。使用测试夹具时按其绑定条件准备角色。换场景前先执行 `agpb_kick all`。

## 2. 构建与部署

- `E:\Plugins-Platform` 下须同层放齐 `hl2sdk-css\`、`hl2sdk-manifests\`、`metamod-source\`（MMS 2.0，Source 1）和 `AgPB\`。
- 先构建 `hl2sdk-css\source-engine-czero\build\{tier0,vstdlib,mathlib,tier1}\*.lib`。Metamod:Source 和 AgPB 都依赖这些静态库。
- 部署目标：`O:\SteamLibrary\steamapps\common\czero-game-x64\cstrike`
- 专服部署目标：`O:\SteamLibrary\steamapps\common\czero-server-x64\cstrike`

2026-11-22 分工：`部署目标` 是监听服，由路点工具使用，供游戏内可视化制作与用户观察。专服用于插件和实际游戏模式的验收，ZR 检测桥部署到专服。每次部署把同一份包的 AgPB 本体、默认配置、路点和 VDF 覆盖到两边。保留 `chcp 65001`、`PYTHONIOENCODING=utf-8` 和日常构建的 `-s css`。

```powershell
cd E:\Plugins-Platform\AgPB
$agpbRequirements = Get-Content -LiteralPath .\AGENTS.md -Raw -Encoding utf8
$agpbListenTarget = [regex]::Match($agpbRequirements, '(?m)^- 部署目标：\s*`([^`]+)`').Groups[1].Value
$agpbDedicatedTarget = [regex]::Match($agpbRequirements, '(?m)^- 专服部署目标：\s*`([^`]+)`').Groups[1].Value
if (!$agpbListenTarget -or !$agpbDedicatedTarget) { throw 'Deployment target missing' }
$agpbSpcomp = Join-Path $agpbDedicatedTarget 'addons\sourcemod\scripting\spcomp64.exe'
New-Item -ItemType Directory -Path build -Force | Out-Null
cd build
cmd /c ('"E:\vs\VC\Auxiliary\Build\vcvarsall.bat" amd64 && chcp 65001 && set PYTHONIOENCODING=utf-8 && py ../configure.py -s css --targets x86_64 --enable-optimize --with-spcomp "{0}" && ambuild' -f $agpbSpcomp)
if ($LASTEXITCODE -ne 0) { throw 'Build failed' }

foreach ($agpbTarget in @($agpbListenTarget, $agpbDedicatedTarget)) {
    xcopy.exe /E /I /Y .\package\addons\AgPB "$agpbTarget\addons\AgPB"
    if ($LASTEXITCODE -ne 0) { throw "Copy failed: $agpbTarget" }
    Copy-Item -LiteralPath .\package\addons\metamod\AgPB.vdf -Destination "$agpbTarget\addons\metamod" -ErrorAction Stop
}
Copy-Item -LiteralPath .\package\addons\sourcemod\plugins\agpb_zr_bridge.smx -Destination "$agpbDedicatedTarget\addons\sourcemod\plugins" -ErrorAction Stop
Copy-Item -LiteralPath .\package\addons\sourcemod\scripting\agpb_zr_bridge.sp -Destination "$agpbDedicatedTarget\addons\sourcemod\scripting" -ErrorAction Stop
```

- `configure.py` 的 `--game csczs|css|csgo` 默认为 `csczs`，映射到 `src/game_target.h` 的 `AGPB_GAME_*` 宏。构建 CS:S / CS:GO 变体时显式指定，CS:GO 真机构建须有 `hl2sdk-csgo` manifest。
- 裸 DLL 在 `build\agpb_mm\windows-x86_64\agpb_mm.dll`。`ambuild` 的 `PackageScript` 按 SourceMod 目录约定直接组装 `build\package\addons\`，包含 `AgPB\bin\win64\agpb_mm.dll`、`AgPB\waypoints\` 和 `metamod\AgPB.vdf`。直接部署目录，保持不压 ZIP。
- VDF 源模板放 `configs/metamod/AgPB.vdf`。源码树不建 `addons/`、`cstrike/` 或 `bin/` 部署目录。
- 新 `.cpp` 必须登记到 `AMBuilder`。修改 `src/` 头文件后，核对 `AMBuilder` 基于头文件内容触发 C++ 消费者重编。
- 部署从 `build\package\addons\` 取产物。启动后用 `agpb_list` 确认 `IBotManager=ok`，专服再用 `agpb_mode_status` 核对 ZR 和实际模式。
- 2026-11-22 补充：仓库根目录的 `waypoints/` 存放可纳入 Git 的正式 AGPW 路点。构建将此目录完整打包到 `addons/AgPB/waypoints/`，部署随 `addons/` 一起覆盖复制。
- 2026-11-26 补充：等用户提供 CS:S 专用 SDK 后再构建和验收 CS:S（`--game css`）。日常 CS:CZS 构建继续使用 `-s css` 选择现有的 `hl2sdk-css/source-engine-czero/` 构建配置。
- 2026-12-01 补充：Steam 原版 CS:S Win64 使用 `hl2sdk-css/css/` 和独立构建目录。以下命令适用于 ABI 16 的 Metamod 稳定版。把 `metamod-source-1.12.0.1231/core` 复制到 TEMP，补齐命令注册宏，再用 `--mms_path` 指定该副本。产物在 `build-css-mm-stable/package/addons/`。

```powershell
cd E:\Plugins-Platform\AgPB
$agpbMmsStable = Join-Path $env:TEMP ("agpb-mms-abi16-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $agpbMmsStable -ErrorAction Stop | Out-Null
Copy-Item -LiteralPath ..\metamod-source-1.12.0.1231\core -Destination $agpbMmsStable -Recurse -ErrorAction Stop
$agpbMmsHeader = Join-Path $agpbMmsStable 'core\ISmmPlugin.h'
$agpbMmsText = [IO.File]::ReadAllText($agpbMmsHeader)
$agpbMmsText = $agpbMmsText -replace '(?m)^(#define META_REGCVAR\(var\)[^\r\n]*)(\r?\n)', '$1$2#define META_REGBASECMD(var) META_REGCVAR(var)$2'
[IO.File]::WriteAllText($agpbMmsHeader, $agpbMmsText)

New-Item -ItemType Directory -Path build-css-mm-stable -Force | Out-Null
cd build-css-mm-stable
cmd /c ('"E:\vs\VC\Auxiliary\Build\vcvarsall.bat" amd64 && chcp 65001 && set PYTHONIOENCODING=utf-8 && py ../configure.py -s css --game css --targets x86_64 --enable-optimize --mms_path "{0}" && ambuild' -f $agpbMmsStable)
if ($LASTEXITCODE -ne 0) { throw 'Build failed' }
```

## 3. 项目铁律

- AgPB 假客户端必须无引擎 AI。任务、路点导航和执行行为由 AgPB 实现，禁止使用 `CCSBot` 或引擎 ZBot AI 代替。
- 本地核心依据感知、内部状态和游戏规则自主选择任务。LLM + harness 负责最高层任务决策与仲裁，提交任务或意图。有效干预由本地执行，无干预、结束或失联后回到本地自主核心。
- 移动、视角、按键和战斗统一由本地核心通过 `CUserCmd` 执行。netvar 写入限开发和诊断。手工弹道跳是运行时例外，允许本地核心为起跳写入 bot 的服务端变量。
- 零特征码、零硬编码 vtable 索引。反射用 SendTable，调用公开虚接口，禁止链接 `server.dll`。
- 路点、连边及跳跃标志一律手工制作。原生 NAV 和几何体检只读，禁止自动导入 NAV 图、自动连线和自动补跳跃标志。
- 目标游戏为 csczs（当前）、CS:S 和 CS:GO。只实现用户确认的游戏差异。实现点用 `AGPB_GAME_<目标>` 显式编译期分支，可用编译期常量，并用 `[game-diff]` 注释说明。禁止为区分游戏而读内存或运行期探测。
- 普通模式（SyPB）与 ZM / ZE（EBot）共用插件、路点格式和核心，通过运行期 profile 区分。
- 普通模式以 SyPB 为行为基线，CS-EBOT 仅作实现对照。移植时对照同名文件，普通模式剔除僵尸专用分支。引擎源码仅用于核实公开接口、物理和伤害规则。遵守 MITNC-1.0，保留移植代码的来源与版权。
  - SyPB `4c364fb` 在 `E:\Plugins-Platform\refs\SyPB`，使用 `Project SyPB\SyPB_BOT\`。`SwNPC\` 和 `AMXX\` 不在移植范围内。
  - CS-EBOT `2333562` 在 `E:\Plugins-Platform\refs\CS-EBOT`，是 ZP / ZE 专用参考。
  - CS:CZS 引擎源码在 `E:\Plugins-Platform\hl2sdk-css\source-engine-czero\`。
- 2026-11-26 补充：普通模式、ZM 和 ZE 复用本地核心的通用移动实现，包括步行、跳跃、爬梯、游泳和路点跟随。模式分支负责各自的玩法决策，例如按感染身份选择守点、按撤离阶段或机关时序选择目标。

- 2026-11-27 补充：登上载具、随载具移动和靠岸离开由所有模式共用。ZE 按当前可登乘的航线选择载具，错过时选择可达的岸路或水路。
- 2026-11-27 补充：ZM、ZE 的人类和僵尸阵营由 Zombie:Reloaded 的 `ZR_IsClientHuman` 和 `ZR_IsClientZombie` 共同确认。只有一个接口返回真时才采用对应身份，身份未知时暂停依赖阵营的行为。
- 2026-12-01 补充：确认感染玩法可用后，由 AgPB 本地判断 ZM 或 ZE。可读取服务器的显式模式配置，缺省时按地图文件名前缀判断。只提供基础身份接口的 ZR 也必须能进入正确模式。

## 4. 编码约定

- 源码用 `/utf-8` 编译。`AMBuildScript`、`PackageScript`、`AMBuilder` 等构建脚本只用 ASCII。
- 字符串和内存操作用 tier1 `V_*` / `Q_*`。`string_t` 先 `STRING()` 再判空串。
- 块注释正文禁止出现 `*/`。源码可用中文注释。面向 GBK 控制台的输出只用英文，HUD 菜单用中文 UTF-8。
