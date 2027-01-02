# AgPB

AgPB 是面向 CS:CZS（Source 1 / Win64）的 Metamod:Source 僵尸逃跑（ZE）bot 插件。
专服通过 SourceMod 桥读取 Zombie:Reloaded 的人类和僵尸身份。本地核心自主选择撤离、守点或追击任务，也可接收外部 agent 提交的路点目标。移动和战斗均通过逐 tick 的 `CUserCmd` 执行。

- 假客户端用 `server.dll` 的 `BotManager001` 创建，**不带任何 AI**；`RunPlayerMove` 与引擎
  驱动真人玩家是同一条路径，不需要特征码、硬编码偏移，也不链接 `server.dll`。
- 常规移动、视角和按键走 `CUserCmd`。手工跳跃连边的弹道初速度按用户授权使用服务端变量。 [项目铁律](AGENTS.md#3-项目铁律) · [手工弹道跳设计](waypoint-workflow/references/authoring.md#手工弹道跳设计)
- 现状 / 进度 / 下一步看 [`PROGRESS.md`](PROGRESS.md)。

## 需要什么

`E:\Plugins-Platform` 下同层放齐这几个目录：

```
E:\Plugins-Platform\
  hl2sdk-css\            # 日常 CS:CZS 构建使用其中的 source-engine-czero
  hl2sdk-manifests\
  metamod-source\
  AgPB\                  # 本插件
```

CS:CZS 的 SDK 静态库必须先编好：`hl2sdk-css\source-engine-czero\build\{tier0,vstdlib,mathlib,tier1}\*.lib`
（Metamod:Source 自身也依赖，缺了直接 `LNK1181`）。
Steam 原版 CS:S Win64 使用 `hl2sdk-css/css/lib/public/x64/` 下的预编译库和独立构建目录。 [构建命令](AGENTS.md#2-构建与部署)

## 构建与部署

命令模板、包目录、部署步骤、红线都在 [`AGENTS.md`](AGENTS.md) §2，这里不重复。
`ambuild` 产出 `build\package\addons\...`（SourceMod 目录约定，不压 zip）。监听服和专服使用同一份 AgPB 本体、路点和默认配置。监听服用于可视化制作路点，专服用于插件和实际游戏模式验收。 [部署模板](AGENTS.md#2-构建与部署)
`server.cfg` 建议设置 `bot_quota 0`，避免引擎自带 bot 干预。

给 ZE 专服打包时，在 `configure.py` 的参数里加 `--with-spcomp "<SourceMod scripting 目录中的编译器完整路径>"`。编译器旁须有 `include/`。`ambuild` 会把 ZR 检测桥编进 `addons/sourcemod/plugins/`。进图后用 `agpb_mode_status` 确认模式和 ZR 状态。 [模式命令](COMMANDS.md)

## 文档

| 文件 | 内容 |
|---|---|
| [`AGENTS.md`](AGENTS.md) | 硬性要求：构建 / 部署红线、项目铁律、编码约定 |
| [`PROGRESS.md`](PROGRESS.md) | 当前状态、待验收事项与下一步 |
| [`COMMANDS.md`](COMMANDS.md) | 控制台命令 / ConVar / 路点编辑器用法 |
| [`waypoint-workflow/README.md`](waypoint-workflow/README.md) | 路点制作、原生控制台/TGA、实走与真实目标验收的统一入口 |
| [战斗验证](combat-tests/README.md) | ZE 索敌、分工、击退与追击 |
| [验证清单](VERIFY.md) | 专服回归、地图实走和工具入口 |

## 许可证

[MITNC-1.0](LICENSE)。ZE 行为参考 CS-EBOT，沿用 SyPB 的武器偏好和难度设置。移植保留原项目的出处与版权。
参考实现：[CS-EBOT](https://github.com/EfeDursun125/CS-EBOT) → [SyPB](https://github.com/CCNHsK-Dev/SyPB) → [YaPB](https://github.com/yapb/yapb)。
