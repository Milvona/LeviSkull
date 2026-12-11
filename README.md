# LeviSkull

**LeviSkull 0.0.1** 是参考 EnderSkull 实现的独立 LeviLamina 插件。插件版本固定为 **0.0.1**，运行于 **Windows x64 / LeviLamina 26.60.14 / BDS 1.26.60.6（协议 2225）**。不要将 DLL 装入 Endstone 或 Linux 服务端。

## 安装

1. 停服，将发布包里的 `mods/LeviSkull` 放入 LeviLamina 服务端。目录至少包含 `LeviSkull.dll` 和 `manifest.json`。不要同时运行注册同一指令的另一份 EnderSkull 插件。
2. 启动服务端，控制台运行 `sk help`。指令和新头颅名称跟随 LeviLamina 服务端语言：简体中文或英文。
3. 如需 Persona 头部预览，将随包提供的 `LeviSkullHeadMask.mcpack` 加入目标世界资源包栈，设置 `texturepack-required=true`，让客户端重连。若原先启用了旧版遮罩包，请从世界资源包栈移除旧包。普通头颅、全身预览、无包 Persona 放置以及盔甲架和展示框不要求该资源包。

## 指令

仅注册 `/sk`，无旧版别名。

| 指令 | 用途 |
| --- | --- |
| `/sk` / `/sk bedrock` | 获取自己的 Bedrock 头颅 |
| `/sk <在线玩家名>` / `/sk bedrock [Xbox 昵称]` | 取在线玩家皮肤；显式 `bedrock` 可查离线外观（需开启） |
| `/sk java <用户名>` | 从 Mojang 获取 Java 玩家皮肤 |
| `/sk texture <哈希或 Mojang URL>` | 从官方材质 CDN 获取皮肤 |
| `/sk avatar [在线玩家名]` | 只向自己显示 60 秒的全身外观预览 |
| `/sk avatar head [在线玩家名]` / `/sk avatar full [在线玩家名]` | 切换头部或全身；头部预览需遮罩包 |
| `/sk avatar give [在线玩家名]` | 发放可放置的 Persona 头颅 |
| `/sk avatar original` / `/sk avatar named` | 对照两种皮肤缓存 ID |
| `/sk avatar rejoin` / `/sk avatar clear` | 60 秒内重连采集 / 清除等待或预览 |
| `/sk help` | 按权限显示帮助，控制台同样可用 |

含空格的昵称用双引号。玩家名与子命令同名时使用显式 `bedrock`。Persona 从原生服务端的当前皮肤读取，预览不写库；只有发放物品时才保存快照。

### 权限与离线查询

默认仅 OP 可用。需要让普通玩家使用时，在 `mods/LeviSkull/data/command-access.json` 写入以下内容并重启。将 `allow_member_persona` 也设为 `true` 才开放 Persona 指令及对应帮助。错误的配置保持 OP 限制。

```json
{"allow_members": true, "allow_member_persona": false}
```

离线 Bedrock 查询默认关闭。在同一数据目录创建空文件 `bedrock-offline.enabled` 后重启。插件只在显式离线查询时把昵称发给 Geyser 查 XUID、向 Minecraft Persona 服务取公开模型。没有公开模型时不替换成默认皮肤；公开模型也不一定等于玩家当前外观。

## 放置、穿戴和展示

- 普通 Java（64×64 PNG）、在线 Bedrock（64×64 或 128×128）和 Persona 的完整快照使用同一套头部动画，可放地面、墙面。离线 Bedrock GLB 头部及配件仍可在地面和墙面显示。
- 玩家头盔槽支持完整快照，旁观者可见；佩戴者和同连接的分屏客户端仍看原版。潜行或滑翔等非站立状态不显示覆盖层。
- 盔甲架按观察者发包，头颅跟随移动、转向、13 种原版姿势及受击动作。只隐藏对应观察者收到的原版头槽，其他装备、掉落和真实乘坐关系不变。
- 普通和荧光物品展示框支持六个安装面、八档 45° 旋转。头颅宽约 3/8 格，假实体中心固定；旋转只改一个方向标记，不重建实体、不重发皮肤。荧光框本身的发光仍由游戏负责。
- 展示框与盔甲架不改真实物品、NBT 或世界记录。缺少对应快照、离线 3D 模型或不支持的架子姿态不生成覆盖层。分屏和不在逻辑线程上的展示包不做同步替换。

## 新数据格式

首次启动会创建 `mods/LeviSkull/data/leviskull.sqlite3`。不打开旧版 `skulls.sqlite3`，不导入旧记录，也不识别旧物品标签或皮肤键。旧头颅仍是游戏中的原版物品／方块，不再显示旧自定义外观；请用 `/sk` 重新发放。不要把旧库改名放到新路径，非当前格式的数据库会被拒绝，不会自动修改。

新物品使用 `LeviSkull` 标签和 `lsk1:` 内容键。SQLite 每个皮肤只写一份快照，不保存兼容裁剪列；放置记录按世界及维度存储。旧式 64×32 Java PNG 也不转换。

## 构建与验证

准备 Windows x64 MSVC 工具链、Windows SDK、LLVM（clang-cl、clang-format）、xmake 3.x 和 PowerShell 7：

```powershell
./scripts/workspace.ps1 Build       # 构建并暂存 DLL 与 manifest
./scripts/workspace.ps1 Check       # 检查 C++ 格式并跑单元测试
./scripts/workspace.ps1 Bench       # 运行无服务端依赖的 Release 微基准
./scripts/workspace.ps1 Pack        # 构建及校验遮罩包、发布 ZIP 和 SHA-256
```

使用脚本可保持源码检出目录干净：同级的 `LeviSkull-local` 集中存放 DLL（`bin/LeviSkull`）、发布包（`dist`）、xmake 项目配置（`.xmake`）、构建产物（`build`）和编译缓存（若启用，`cache`）。隔离测试服和日志也放在这里的 `qa` 中。可通过 `LEVISKULL_WORKSPACE` 指定其他源码树之外的目录。SQLite 静态链接，Python 只用于隔离服烟测。

- 源码参照 [LeviLamina 的 C++ 规范](https://github.com/LiteLDev/LeviLamina/blob/v26.60.14/AGENTS.md)，按 [AGENTS.md](AGENTS.md) 的职责直接分在 `src` 下。只有 `src/server` 依赖 LeviLamina SDK；`src/windows` 提供 Windows 平台实现。测试在 `test`，遮罩配置和二进制夹具在 `assets`。
- Windows 默认复用 LeviLamina SDK 预编译头；用 `./scripts/workspace.ps1 Build -NoNativePch` 可关闭。用 `./scripts/workspace.ps1 Format` 应用 C++ 格式。
- 地面头颅按需查库，候选直接引用已加载的区块记录，优先创建最近的待显示头颅。回收只遍历已经加载的区块数据，不扫描持久化索引；稀疏区块测试的 16 个范围区块只查 2 个有记录区块。
- 放置变更按维度和区块处理。同一区块内的删除至多触发一次 SQLite 存在查询；若有成功写入的头颅则无需查空。未加载的区块不当作头颅已拆除。
- 地面和展示框在同一轮刷新共享方块快照；方块变更和与快照不一致的展示框更新令旧快照失效。生效前仍核对真实方块、安装面与展示物品。
- 穿戴候选按维度分组，观察者只遍历同维度佩戴者，再按网络可见性和距离选取目标；不在锁内发包。盔甲架在移动包里只解析一次运行时 ID；展示框按预热和到期时间调度，空闲时不扫描整个观察者表。
- 四种场景共用有预算的皮肤缓存。有效缓存命中不重复检查皮肤键的十六进制正文；从 SQLite 读出的快照仍核对内容与键是否一致。
- `python ./scripts/smoke_server.py ../LeviSkull-local/qa/server` 验证已暂存插件的隔离 BDS 启动、命令、SQLite 和正常停服。微基准不包含发包或整服 TPS；最终画面仍需按 [客户端验收清单](docs/CLIENT_SMOKE.md) 检查。
