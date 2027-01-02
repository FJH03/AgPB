# ZE 导航专项回归

根据改动选测。先按[实走验收](route-validation.md#准备夹具)加载所需夹具。换场景前执行 `agpb_kick all`。

## 任务与身份

- 用 `agpb_bot_info`、`agpb_bot_tasks` 和 `agpb_wp_probe_lifecycle` 对照同一玩家的任务、路线和实际输入。停止、冻结或死亡后检查按键释放，恢复后检查路线归属。
- 专服用 `agpb_mode_status` 核对 ZR 可用及首感染状态。感染后应放弃人类守点或拆障任务，转入追击。身份未知时检查阵营行为是否暂停。
- 验证冻结、换队、死亡或重生时按需加载 `agpb_behavior_fixture`，完成后执行 `agpb_reg_clear`。批量采样可用 [verify_lifecycle.py](../verify_lifecycle.py) 复核。

## 清障与续路

1. 对照 BSP 找到目标，执行 `agpb_obstacle_entity "目标名"`。需要跟踪伤害时，加载 `agpb_clearance_probe`，按实际实体编号执行 `agpb_wp_probe_clearance_watch ent 编号`。
2. 用 `agpb_bot_clearance` 和 `agpb_wp_probe_clearance 玩家槽位` 核对清障者、弹药变化和障碍血量。另查掩护者是否继续索敌。分工规则见[战斗验证](../../combat-tests/README.md)。
3. 比较开路前后 `agpb_wp_path 起点 终点` 的结果，确认 bot 实际通过。结束后执行 `agpb_wp_probe_clearance_clear`。已有采样可用 [verify_clearance.py](../verify_clearance.py) 复核。
