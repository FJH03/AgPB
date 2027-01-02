# 命令与 ConVar

> 控制台输出一律英文（控制台是 GBK）；HUD 菜单是中文。
> 命令用法速查见文末「打点流程 / 跳跃边 / 蹲行点」。

## bot / 调试

监听主机用 `agpb_menu` 打开主菜单。按 `1` 进入机器人管理、`2` 进入功能菜单、`3` 填满服务器、`4` 请求存活的 AgPB 通过游戏规则自杀。游戏根据存活队伍和地图目标判定回合结果。

机器人管理页 `1` 快速添加、`2` 指定添加、`3` 随机踢出、`4` 踢出全部、`5` 按名单分页踢出。名单显示当前 T / CT 队伍，按 `9` 翻页、`0` 回上一页或机器人管理，踢出成功后关闭。
快速添加使用 `agpb_difficulty`，通过人数自动选队。指定添加依次选技能、性格、队伍和该队外观。
队伍页 `1` 选匪方、`2` 选反恐方、`5` 自动选队并随机外观。CS:CZS 外观页 `1–5` 选固定外观，第 `5` 项是民兵或俄罗斯特种部队，第 `6` 项随机。CS:S 和 CS:GO 外观页按 `5` 随机。

主菜单 `3`「填满服务器」依次选队伍、难度和性格，按当前空位逐个添加 AgPB。专服也可在服务器控制台用 `agpb_fill`，或用 `agpb_fill normal` 按普通 40–60 填满。每个机器人在所选技能区间内独立抽取技能，外观随机。指定队伍时沿用 SyPB 的规则，将 `mp_limitteams` 和 `mp_autoteambalance` 设为 `0`。

| 功能菜单 | 用法 |
|---|---|
| `1` 武器模式 | `1` 匕首、`2` 手枪、`3` 霰弹枪、`4` 冲锋枪和机枪、`5` 步枪、`6` 狙击枪、`7` 全部。匕首模式限制战斗用枪和新投雷。第 2–6 项限制购买的枪械类别，已持有的武器仍可使用。 |
| `2` 路点菜单 | 打开 ZE 路点编辑器。 |
| `3` 选择性格 | 使用当前 `agpb_difficulty`，依次选择性格、队伍和外观后添加一只机器人。 |
| `4` 调试模式 | 切换 `agpb_debug`。观战时显示当前 bot 的路线和目标。 |

在 `server.cfg` 设置 `agpb_auto_players 24` 可自动补位。默认等首位真人进游戏再添 bot，按真实连接和已有 bot 增减人数，24 槽保留一个可用槽给下一个真人。一次性填充队列完成后，自动补位才继续按目标人数工作。

创建 bot 时，从已配置的姓名表随机取一个未被占用的名字。优先读取 `addons/AgPB/configs/names.cfg`，缺少该文件时读取 `addons/AgPB/configs/defaults/names.cfg`。姓名表为空或用尽时采用编号名。

三个游戏目标共用 `ClanTagChanged` 设置英文难度战队标签。随机难度、菜单添加和填服按每只 bot 的实际技能确定档位。用 `agpb_bot_combat_info` 可核对。加入时开启了标签的 bot，通过 `agpb_bot_difficulty` 改档时会更新标签。CS:GO 的构建与标签显示待验。 [标签验收](VERIFY.md#难度战队标签)

| 难度 | 实际 skill | 战队标签 |
|---|---|---|
| 0 | 1–29 | `[Easy]` |
| 1 | 30–49 | `[Normal]` |
| 2 | 50–79 | `[Hard]` |
| 3 | 80–99 | `[Expert]` |
| 4 | 100 | `[Godlike]` |

| 命令 | 说明 |
|---|---|
| `agpb_add [team]` | 创建 bot：1=观察者 2=T 3=CT（默认用 `agpb_team`） |
| `agpb_fill [default\|normal] [auto\|t\|ct]` | 一次性排队填满当前空位。默认按 `agpb_difficulty` 并按人数选队。`normal` 为普通 40–60。 |
| `agpb_bot_team <idx> <team>` | 运行时切换队伍 |
| `agpb_list` | 列出所有 bot（队伍 / 血量 / 武器 / 坐标） |
| `agpb_mode_status` | 显示 `effective=ze`、当前地图、ZR 可用状态及 `before_first_infection`。 |
| `agpb_bot_info [idx\|all]` | 只读生命周期快照，默认全部：身份、地图 / 回合代次、存活 / 队伍、任务 / 路线归属、终点计时、清理原因，以及最近实际提交的 CUserCmd |
| `agpb_bot_clearance [idx\|all]` | 独立只读清障快照，默认全部：完整目标 / 武器句柄、路线owner / goal、破坏任务 / 预算、武器状态、最近实际CUserCmd及累计提交攻击次数 |
| `agpb_kick <idx\|all>` | 移除 bot。`all` 同时取消填充队列并关闭自动补位。 |
| `agpb_netlist <bot-idx> [filter]` ｜ `agpb_netlist ent <edict-idx> [filter]` | 打印实体 SendTable 字段（名字 / 偏移 / 当前值） |
| `agpb_nethandle <idx> <field>` | 解包 EHANDLE 并解析回实体（entry / serial / class） |
| `agpb_obstacle_entity <targetname>` | **只读诊断**，查询实体位置、模型、碰撞组、血量及 BSP 上游机关。`effect` 区分通路、发车和伤害区启用，`conditional` 表示分支条件待定，`delay` 只含显式输出延时 |
| `agpb_ents [class-filter]` | 列出世界实体（edict 下标 / 类名 / 血量 / 坐标） |
| `agpb_netwrite <bot-idx> <field> <value> [element]` ｜ `... ent <edict-idx> ...` | **开发 / 诊断工具**：写网络字段并打印邻字段对照；不作为 bot 的行为手段（[`PROGRESS.md`](PROGRESS.md) 问题 14） |

`agpb_bot_info` 的 `cmdnum` / `cmdtick`、`buttons` / `move` / `view` 来自最近实际提交的
CUserCmd，读取时可能早于当前 tick。停止、死亡、换队或回合变化后应跨至少两个 tick 再取样，
并连续核对命令序号递增、输入释放和任务 / 路线状态；一帧快照不能代替生命周期验收。
清障诊断的 `attackcmds` 只统计实际提交含 `IN_ATTACK` 的命令，伤害与破坏另以真实事件和目标状态确认。

## ZE 自主任务与战斗

专服保留 `agpb_zr_bridge.smx`。AgPB 按同一用户的 `ZR_IsClientHuman` 和 `ZR_IsClientZombie` 结果判断阵营。两者恰有一个为真才使用该身份。身份未知时暂停阵营行为，首感染前不凭 T / CT 队伍猜敌友。

- 人类先走[手工标记的必经点](waypoint-workflow/references/authoring.md#勘察与手工编辑)，走完或未标记时按撤离距离选目标。接近传送框时，在框内通过双向步行边连接的 `CAMP` 点中挑选空位，优先与队友拉开距离。没有合适的点就守入口。传送后释放站位，按出口继续寻路。
- 同路段至少 3 名人类 bot 时，约三分之一开路，其余持枪掩护。单只追兵逼近或有人同时看见 1024 单位内的两只僵尸时，前队缩至四分之一，至少留 1 人。16 人成组时，平时 5 人开路、11 人掩护，受压时 4 人开路、12 人掩护。后队遇险边退边打。
- 人类根据通路和机关关系选择射击、按键或触碰。每 200 剩余血量安排 1 名拆障手，余数进一。附近 bot 的拆障名额按前队比例计算，射手交接时可能短暂重叠。贴脸时先自保。
- 开火、换弹和视线变化都会影响分工。换弹或射线被挡时腾出名额。其他人继续索敌，优先兼顾距离相近且火力较少的目标。僵尸在 224 单位内时优先按距离集火。僵尸失去目标后沿撤离路线搜索。
- `agpb_radio 1` 启用阵营无线电。`agpb_combat` 和单个 bot 的战斗开关控制本地战斗。

| 命令 | 说明 |
|---|---|
| `agpb_bot_auto <idx\|all> [0\|1]` | 切换自主任务；不写第二个参数等于 `1`。切换时清当前任务和路线，关闭手动漫游；`0` 后 bot 待命，`1` 后重新规划 |
| `agpb_bot_tasks [idx\|all]` | 查看 ZE 身份、目标、驻守状态、已到达的穿越点、等待的传送出口和任务归属。 |
| `agpb_bot_combat <idx\|all> [0\|1]` | 切换指定 bot 的本地战斗；省略开关等于 `1`，还须全局 `agpb_combat=1` |
| `agpb_bot_combat_info [idx\|all]` | 只读目标完整句柄 / userid、武器、瞄准、镜位、实际攻击命令 / 弹药消耗、任务与路线归属，以及 difficulty / skill / 反应和后坐力状态 |
| `agpb_bot_weapon_info [idx\|all]` | 只读列出实际拥有武器的完整句柄、弹匣 / 备弹、固定切枪顺序、当前装备与消音器状态，并回显等待确认、冷却 / 重试与累计切枪命令数 |
| `agpb_bot_buy_info [idx\|all]` | 只读查询购买阶段、账户余额、队伍经济和引擎确认的购买结果 |
| `agpb_bot_difficulty <idx\|all> <0..4>` | 给已有 bot 设置 SyPB 难度并在该档范围内重新选择 skill；清当前战斗目标，不改自主开关 |

## 可选 agent 意图

本地 ZE 核心默认自主运行。外部 agent 可通过控制台命令或 Python 客户端提交短时目标。
外部调用者只给路点目标，由现有任务仲裁、手工图导航和 CUserCmd 执行移动 / 瞄准 / 按键。

| 命令 | 说明 |
|---|---|
| `agpb_agent_combat_override 0\|1` | 默认 `0`。设为 `1` 后允许外部提交和续期 `move` / `camp`。切回 `0` 立即释放外部意图及其所属任务，交回本地核心。 |
| `agpb_agent_state` | 只读当前地图代次 `mapserial`、回合代次 `round`、实际 bot `userid`、租约及本地任务状态。scope 行回显 `combat_override`。 |
| `agpb_agent_intent <mapserial> <round> <userid> move\|camp <wp> <ttl>` | 在当前地图 / 回合和该 bot 身份下提交目标；TTL 为有限的 `0.5..30` 游戏秒，仅接受ZR 身份已知、存活且 `auto=1` 的 bot |
| `agpb_agent_intent <mapserial> <round> <userid> clear` | 释放该 bot 的意图及其拥有的路线 / 清障子任务，交回本地任务 |

关闭外部战斗干预时，状态查询和意图 `clear` 仍可用。提交目标前在服务器设置 `agpb_agent_combat_override 1`，再查询当前 scope 和实际 userid。
有效意图优先于本地目标。清障以绑定意图 token 的子任务运行，状态显示 `clearing`，完成后继续原目标。
同目标、同模式续期保留 token 与当前 hop；TTL 在挂起和战斗期间继续计时。
`move` 到达即释放，`camp` 到达后保持至租约到期；过期、失败、清除或生命周期变化后自动回到本地核心，
释放只清理该意图拥有的路线及执行子任务，随后回退本地自治。没有后续续期时按 TTL 释放；接口不改变自主开关，
手动 `agpb_bot_stop` 后仍保持停止，须用户显式重新开启 auto。

`tools/agpb_agent.py` 向已运行的原生控制台会话提交有限时长的目标并续期；须显式 `--run`，
使用实际 `--userid`、`--mode move|camp`、`--waypoint`、`--session-name` 和 `--session-directory`。
默认续期 10 墙钟秒、TTL 为 3 游戏秒；客户端不打开 auto、不接管既有租约，退出后停止续期，
保留最后期限供本地核心自动回退。原始回执保留在它打印的系统 TEMP 目录。

## 路点：基础操作

| 命令 | 说明 |
|---|---|
| `agpb_wp_add [x y z]` | 加路点；不给坐标就用「你」的位置 |
| `agpb_wp_del <idx>` | 删路点（后面下标前移，连边自动修正） |
| `agpb_wp_link <from> <to> [flags]` | 连边（双向）；flags：1=跳 2=连跳 4=仅通视 |
| `agpb_wp_unlink <from> <to>` | 断开连边 |
| `agpb_wp_jumpvel [from to] [x y z]` | 查询 / 设置现有有向跳边的三维初速度；省略 from/to 时使用最近点 → 准星目标 |
| `agpb_wp_list [max]` | 打印路点与连边 |
| `agpb_wp_nearest` | 离你最近 / 最远的路点下标和当前世界坐标 |
| `agpb_wp_save` / `agpb_wp_load` | 存盘 / 重读 `addons/AgPB/waypoints/<map>.agpw` |
| `agpb_wp_clear` | 只清内存，不动文件 |
| `agpb_wp_path <to>` ｜ `<from> <to>` | 跑 A* 并打印每一跳（单参数时起点取离你最近的点） |
| `agpb_wp_dist <from> <to>` | 沿路点图的路径代价（梯子 / 蹲点位 ×2） |

## 复用 SyPB 配置

将旧 SyPB 的 `language/en_names.cfg` 等姓名文件复制为游戏目录下的 `addons/AgPB/configs/names.cfg`。使用 UTF-8，每行一个名字，新建 bot 时读取。分发包在 `configs/defaults/` 提供默认姓名表。

旧 SyPB 的 `general.cfg` 可以原样放进 `addons/AgPB/configs/`，插件启动时读取 `PersonalityNormal`、`PersonalityRusher`、`PersonalityCareful`、`GrenadePercent`、`GrenadeMoney`。数字编号和顺序沿用 SyPB。另有同格式的 `weapons.cfg` 覆盖入口，其优先级高于 `general.cfg`。分发包仅部署 `configs/defaults/` 下的默认文件。

## 路点：菜单与编辑器

监听主机用 `agpb_menu` 打开左上角 HUD 菜单。按 `2`「功能」→ `2`「路点菜单」进入编辑。
菜单每 3 秒续显，按 `0` 退出或返回页面标出的上级。取不到消息 id 时回落成控制台文本菜单。
菜单里的「起点」= 离你最近的路点（75 单位内），「终点」= 准星指向的点（没有就用缓存点）。

| 菜单 | 键位 |
|---|---|
| 路点操作第 1 页 | `1` 显示 / 隐藏、`2` 缓存、`3` 创建连线、`4` 删除连线、`5` 添加路点、`6` 删除路点、`8` 设置半径、`9` 下一页 |
| 路点操作第 2 页 | `1` 统计、`2` 编辑辅助、`3` 设置标志、`4` 检查后保存、`5` 直接保存、`6` 加载、`7` 检查、`8` 穿墙、`9` 上一页。检查后保存会拦住空图、无效索引、自连和孤立点。跳跃几何提示供人工复核。 |
| 编辑辅助 | `1` 传送、`2` 切换连线显示范围、`3` 配色说明、`4` 切换路点序号、`5` 更多路点类型、`6` 更多路点标志。 |
| 创建连线 | `1` 出向、`2` 入向、`3` 双向、`4` 跳跃、`5` 僵尸叠罗汉标记、`6` 仅通视、`7` 删除、`0` 返回。 |
| 添加路点 | `1–3` 普通／匪方／反恐方、`4` 回避、`5` 救援、`6` 驻守、`8` 地图目标、`9` 手工跳跃点。 `7` 用于切换已有绑定载具点的直升机标志。 |

| 命令 | 说明 |
|---|---|
| `agpb_menu [n]` | 打开菜单 / 直接选第 n 项（`menuselect n` 等价） |
| `agpb_wp_show [0\|1]` | 开关路点绘制 |
| `agpb_wp_labels [0\|1]` | 每个点上方画下标 |
| `agpb_wp_alllinks [0\|1]` | 画所有连线 / 只画最近点的连线 |
| `agpb_wp_cache` | 把最近点存成连线目标，回显当前世界坐标 |
| `agpb_wp_type <type>` | 在你脚下加指定类型的点：`normal` `t` `ct` `avoid` `rescue` `camp` `zmhmcamp` `goal` `jump` `crouch` `ladder` `usebutton` `sniper` `lift` `fallcheck` `fallrisk` |
| `agpb_wp_flag <flag\|clear>` | 切换最近点上的标志。`zmhmcamp` 用于 ZE 人类开局目标。`helicopter` 用于已绑定的 `TRANSPORT` 点。`clear` 保留载具绑定和直升机标志 |
| `agpb_wp_radius <0..255>` | 设最近点的到达半径 |
| `agpb_wp_reach [idx]` | 按目标当前世界坐标检查从脚下位置可否走到、是否需要跳 |
| `agpb_wp_connect <out\|in\|both\|jump\|boost\|visible>` | 连线：起点 = 最近点，终点 = 准星指向的点 |
| `agpb_wp_cut` | 断开「最近点 ↔ 目标点」 |
| `agpb_wp_teleport [idx]` | 传送到路点的当前世界坐标。载具未找到时提示不可用。需要 `sv_cheats 1` |
| `agpb_wp_noclip` | 开 / 关 noclip（需要 `sv_cheats 1`） |
| `agpb_wp_check` | 结构 + 几何校验：越界 / 自连 / 孤立点 /「该跳但没打标志」的边 |
| `agpb_wp_stats` | 统计各类点与连线数 |
| `agpb_wp_legend` | 打印配色说明 |

可破坏桥面可用 `agpb_wp_flag fallcheck` 标记 75 单位内最近的已有桥面点，再用 `agpb_wp_save` 存盘。ZE 的寻路与行进都会检查带标记端点的普通步行边沿线是否还有地面支撑。标出真正踩在可破坏面上的点。两端都未标记的直连边需手工调整，确保跨桥路线经过标记点。桥头安全点可继续用作备用路线的分岔点。跳边、梯子和电梯使用各自的通行规则。

`PATH_JUMP` 在寻路和起跳前只检查标有 `FALLCHECK` 的起跳点和落点。离地后继续检查已标记的落点。落点支撑消失时，bot 释放路线输入，保留原生运动，等实际接地或进入腰深水后按原目标重新寻路。

`agpb_wp_show 1` 中的蓝／红标线显示单点有无支撑。用 `agpb_wp_path <from> <to>` 核对当前能选到哪些路。已在走的路线遇到支撑消失时，bot 会停下并尝试按原目标重新寻路。

加点默认到达半径（固定值，自动算已删）：精确类（`AVOID` / `LADDER` / `GOAL` / `RESCUE` / `CROUCH`）= **0**，
`CAMP` = **32**，`JUMP` 起跳点 = **4**，其它（普通 / T / CT）= **64**；要改就 `agpb_wp_radius <n>`。

跳跃初速度沿用 SyPB 的**起跳前世界坐标 XYZ 速度**，单位 units/s，每分量 -2000..2000，默认 `0 0 0` 保留普通跳跃与原有动量。非零向量在该次连接起跳时只注入一次；Z 随后叠加游戏原生的竖直跳跃冲量。起跳视角直接对准向量的水平朝向；零向量或纯竖直向量使用落点方向。

```text
agpb_wp_jumpvel                 // 查询最近点 -> 准星目标的已有跳边
agpb_wp_jumpvel 0 480 60        // 设置这条跳边的世界 XYZ 初速度
agpb_wp_jumpvel 109 110 0 480 60 // 显式指定起点、终点与 XYZ
agpb_wp_save
```

命令仅修改已有 `PATH_JUMP` 方向，不创建连线或补跳标志。`0 0 0` 解除该方向的自定义初速度。保存非零速度时升级为 AGPW v2；旧 v1 自动读取为零，v2 保存不降级。3D 工具也可按目标编号编辑跳边 XYZ。普通 CROUCH 可与跳跃同存，不因已蹲或蹲起过渡拒绝起跳；原生引擎依据实际姿态选择跳跃冲量。当前非零注入仅覆盖静态世界地面支撑；冻结、水中及实体 / 移动支撑等待或按原有限恢复退出。每次起跳按需临时调整当前 bot 的限速字段，提交后立即恢复；全局连跳设置保持原值。设计与验收顺序见[手工弹道跳设计](waypoint-workflow/references/authoring.md#手工弹道跳设计)：先实际看多视角截图和碰撞，再手工调参及逐向实走。

## 最小导航

| 命令 | 说明 |
|---|---|
| `agpb_bot_goto <idx> [wp]` | 切到手动模式并让 bot 沿现有手工路点图的 A* 路线走到目标（不给 wp = 准星指向 / 缓存点） |
| `agpb_bot_stop <idx\|all>` | 清任务和路线，关闭自主任务与漫游，停止行走；恢复自主须显式执行 `agpb_bot_auto <idx> 1` |
| `agpb_bot_obstacle <idx> [wp\|-1] [stuck=0\|1]` | **只读诊断**：按 ZBot 思路扫路径体积；默认检查当前路线，显式 wp 则从 bot 当前坐标直扫该点（不寻路）。`stuck=1` 扩大近处检测体积；停止后需显式给 wp。输出实体、碰撞组、位置、可见性与可破坏候选，未知受伤属性报 `unknown` |
| `agpb_bot_roam <idx\|all> [0\|1]` | 切到手动模式并清当前任务 / 路线；`1` 沿现有路点图随机漫游（无路线时选可达点，到达后再选），`0` 停止。会避开别的 bot 的目标点，地面移动共用玩家避碰执行；不加参数 = 开 |
| `agpb_bot_vel <idx> <x> <y> <z>` | **开发用**：下一 tick 直接覆盖 `m_vecVelocity`；不代替正式跳边的 XYZ 初速度执行路径 |
| `agpb_bot_testweapon <idx> <weapon_m4a1\|weapon_usp\|weapon_knife> [only]` | **sv_cheats 测试夹具**：仅活着且无路线的 bot 可用；公开 IBotController 创建 / 配备武器，`only` 先清空物品。仅用于构造武器测试条件，不参与 AI 决策 |

行走时会自动处理可见、符合筛选的可破坏障碍：使用持有枪械瞄准 / 开火 / 换弹，近处持刀可挥刀，
暂停移动但保留原路线，障碍消失或移出路径后自动续路。卡住时也会扩大近处探测。
远处持刀优先换有弹枪械，只有刀则继续接近；近处超出保守近战探测距离时也尝试换枪。
枪口 / 近战射线被玩家或其他物体挡住时不攻击；每个障碍最多处理 10 秒，连续六次攻击没有确认伤害或破坏则停止。
失败会终止被障碍挡住的当前任务 / 路线并输出原因；手动 `goto` / `roam` 停止，
自主模式保留开启并在短暂延迟后重新规划目标。`agpb_obstacle_debug` 只控制额外诊断，
自动破坏不依赖它；`agpb_bot_obstacle` 本身仍是只读查询。生命值可由公开只读 key 查询补读，
未暴露的受伤属性保持 `unknown`，候选判断不等于保证可破坏。

## 可选回归夹具

以下命令由选装的 SourceMod 夹具提供。见[加载说明](waypoint-workflow/references/route-validation.md#准备夹具)和[专项回归](waypoint-workflow/references/regression-checks.md)。场景准备命令需 `sv_cheats 1`。

| 命令 | 说明 |
|---|---|
| `agpb_wp_probe_state` | 只读玩家身份、实际队伍 / 存活、位置 / 速度 / 视角、按钮、真实冻结标志和事件计数 |
| `agpb_wp_probe_lifecycle` | 只读生命周期计数及最近真实事件缓存；`replay=1` 保留原序号，不表示新事件 |
| `agpb_wp_probe_clearance_watch name\|ent value` | 独立clearance probe：按唯一targetname或实体idx锁定已有物件的完整SM EntRef，最多16个；需SDKHooks实际加载成功 |
| `agpb_wp_probe_clearance slot` | 查询所有被观测物件、该玩家真实武器状态、伤害 / 破坏 / 开火计数及64条真实事件缓存 |
| `agpb_wp_probe_clearance_clear` | 仅取消clearance观测与钩子，不删除或改变游戏物件 |
| `agpb_jump_probe_arm <bot-slot> <human-slot> [seconds]` / `agpb_jump_probe_clear` | 只读跳跃探针：绑定同队身份，限时观察真实跳跃、逐tick位置 / 速度 / 限速与落地 |
| `agpb_jump_probe_sweep <bot-slot> sx sy sz tx ty tz` | 只读实际玩家体积扫掠及五层高度射线，打印碰撞位置 / 实体 |
| `agpb_jump_prepare <bot-slot> <human-slot> x y z [yaw]` | 独立准备夹具，需sv_cheats=1、唯一同队AgPB且输入释放；仅把bot放到明确起点并清速度，后续两帧只读回报 |
| `agpb_reg_lifecycle_freeze bot_slot human_slot seconds [after_seconds]` | 同队存活 bot 的有限时 point_viewcontrol；持续 0.5..15 秒，可延迟 0..5 秒，实际冻结须读回确认 |
| `agpb_reg_lifecycle_kill bot_slot human_slot` | 同队 bot 的真实死亡准备；拒绝与点控重叠 |
| `agpb_reg_lifecycle_respawn bot_slot human_slot` | 同队已死 bot 的真实重生准备；拒绝与点控重叠 |
| `agpb_reg_lifecycle_team bot_slot human_slot SPEC\|SAME` | 仅场景准备：先观察者，再加入锚定真人所在队；核心换队回归使用 `agpb_bot_team` |
| `agpb_reg_clearance_arm stop\|death bot_slot human_slot core_idx` | fixture1.2：单个AgPB fake与活真人同队、core_idx=0；首次真实weapon_fire后跨tick记录快照，再标准stop / 真实自杀；10秒未执行则取消 |
| `agpb_reg_clear` | 取消真人输入、生命周期及fire-arm请求，并通过引擎 Disable 恢复存活点控对象；随后须 probe 确认 |

结束测试前释放点控并确认 `frozen=0`、视角恢复。

## ConVar

| ConVar | 默认 | 说明 |
|---|---|---|
| `agpb_enable` | 1 | 0 = 不驱动 bot（路点编辑器 / 绘制 / 菜单不受影响） |
| `agpb_team` | 2 | `agpb_add` 不带队伍参数时用的默认队 |
| `agpb_auto_players` | -1 | `-1` 关闭。其他值为总人数目标，计入已连接和仍在连接的客户端，最多补到槽数减一。只增减 AgPB。 |
| `agpb_join_after_player` | 1 | 自动补位等至少一个真人进入游戏才添加 bot。设为 `0` 可空服补位。 |
| `agpb_nametag` | 1 | 新建 bot 是否显示英文难度战队标签。设为 `0` 后加入的 bot 关闭标签。 |
| `agpb_radio` | 1 | 启用 ZE 阵营无线电。 |
| `agpb_combat` | 1 | ZE 本地战斗总开关。对应 bot 的战斗开关也须开启。 |
| `agpb_difficulty` | 3 | 新建 bot 的 SyPB 难度 `0..4`，`-1` 在 1–100 内随机。已有 bot 用 `agpb_bot_difficulty` 修改。 |
| `agpb_combat_debug` | 0 | 输出战斗目标取得 / 释放诊断 |
| `agpb_weapons_debug` | 0 | 输出实际提交的切枪、换弹及次攻击命令，回显任务归属和提交后的实际装备 |
| `agpb_obstacle_debug` | 0 | 1 = 行走时每 0.25 秒输出路径障碍变化；卡住时输出扩大检测结果。只控制额外日志，自主破坏 / 续路不依赖此开关 |
| `agpb_wp_show` | 0 | 绘制路点 |
| `agpb_wp_labels` | 0 | 画下标 |
| `agpb_wp_alllinks` | 1 | 画所有连线 |
| `agpb_wp_thick` | 3 | 线宽（1..5，叠画遍数） |
| `agpb_wp_xray` | 1 | 连线穿墙可见 |
| `agpb_wp_maxjump` | 57 | 几何判定的最大跳跃高度（CS:S 站立跳） |
| `agpb_wp_hullmode` | 0 | 0=自动 / 1=老 CS:S 体积 / 2=CS:GO 风格体积 |

## 用法速查

**打点流程**

```
agpb_wp_type normal      // 站在 A 点打第一个点
// 走到 B 点
agpb_wp_type normal
agpb_wp_cache            // 把 B 存成目标点（也可以直接用准星指）
// 回到 A 点附近；最近点必须是 A，目标点才是 B
agpb_wp_connect both     // 连接最近点 <-> 目标点（双向）
agpb_wp_check
agpb_wp_save
```

**跳跃边**（照 EBot 的 `AddPath(type=1)`）：站在起跳点 → 准星指向落地点 →
`agpb_wp_connect jump`（或菜单「创建连线 → 跳跃连线」）。一条命令做三件事：

- 边打 `PATH_JUMP`，**单向**（起跳点 → 落地点）
- 起跳点打 `JUMP` 标志，半径压到 **4**（先站准再起跳）
- 反向也要跳就站到落地点再连一次

**蹲行点**（CROUCH 的语义是「必须蹲着才能到达」）：放在低矮通道内部、两端各一个；
蹲行点默认半径 0（精确到达），别手动调大，否则会提前算到达。

**绘图配色**

- 点：下半截=基础色（CAMP 青 / GOAL 紫 / LADDER 棕 / RESCUE 白 / AVOID 红 /
  FALLCHECK 灰 / USEBUTTON 蓝 / JUMP 黄 / CROUCH 紫罗兰 / LIFT 墨绿 / 其它绿），
  上半截=附加色（SNIPER 暗金 / T 红 / CT 蓝 / FALLRISK 粉）
- 连线：JUMP 红 / BOOST 蓝 / VISIBLE 通视绿、被挡橙 / 双向黄 / 单向白 / 单向入边墨绿
- 半径=蓝框；缓存点=黄线；准星指向点=白线

### 终点停稳

- 普通路线的中间节点仍连续穿行；最终节点用CUserCmd减速/制动，实际落地、水平误差在有效半径内、
  脚底高度误差不超过4、速度不超过5且连续稳定0.8秒才报告arrived。有效半径为max(人工计划radius,4)，
  控制目标另留0.5单位内侧余量，AGPW原始radius不改。跳跃到终点先完成落地，不在空中刹停。
