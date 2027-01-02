# ZE 验证清单

## ZE 专服回归

1. 按[项目配置](AGENTS.md#2-构建与部署)部署，用现有启动脚本开服。检查 `agpb_list` 的 `IBotManager=ok`，以及 `agpb_mode_status` 的 `effective=ze` 和 `zr=available`。
2. 空服测试临时执行 `agpb_join_after_player 0`、`agpb_auto_players 20`。等 20 人全部进入后开新回合。母体比例为 5 时应产生 4 个母体。
3. 按[战斗验证](combat-tests/README.md)检查身份、索敌和清障。忧郁之夏重点看前两道框是否分散守点、传送后能否放弃旧目标并继续前进。
4. 换场景前执行 `agpb_kick all`。测试结束后恢复临时配置，结论写入 [PROGRESS.md](PROGRESS.md)。

## 按改动选测

- [地图目标](waypoint-workflow/references/map-types.md)与[实走验收](waypoint-workflow/references/route-validation.md)覆盖特殊通路、机关、载具和结算。
- [导航专项回归](waypoint-workflow/references/regression-checks.md)覆盖任务中断、身份变更和清障续路。
- 控制台用法见 [COMMANDS.md](COMMANDS.md)。手动 `agpb_bot_goto` 会关闭自主任务，回到实战前使用 `agpb_bot_auto all 1`。

## 难度战队标签

启用 `agpb_nametag`，对照 `agpb_bot_combat_info` 的实际 skill、游戏内标签和切换难度后的显示。
