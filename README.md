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

准备 Windows x64 MSVC 工具链、Windows SDK、LLVM clang-cl 和 xmake：

```powershell
xmake repo -u
xmake f -y -p windows -a x64 -m release
xmake -y LeviSkull
xmake test -y
./pack/build-head-mask.ps1
./pack/build-release.ps1
```

输出位于 `bin/LeviSkull` 及 `dist`。可用 PowerShell 7 执行 `./pack/build-head-mask.ps1` 重建配套遮罩包。SQLite 静态链接，运行插件不需要 Python；Python 只用于隔离服烟测。

- Windows 默认复用 LeviLamina SDK 预编译头，可通过 `xmake f --native_pch=n` 关闭。本机关闭对象缓存、仅重新编译插件入口并链接 DLL，每组两次实测中位数从 28.2 秒降至 21.4 秒；这不是全量构建耗时。
- 地面头颅从有记录的区块索引按需查库。现有稀疏区块用例同样 16 个区块只需读取 2 个有记录的区块。
- 皮肤和区块读写复用 SQLite 预编译语句。四个场景共享有大小上限的 LRU 缓存；同一测试中 64 个佩戴者共享一份皮肤。地面头颅达到当轮发包预算后，不再预先加载剩余候选的皮肤。
- 稳定展示框只周期性校验已选中的候选，不在每 tick 对所有候选查原生区块。只在有工作时获取在线玩家列表，同一 tick 的场景复用该列表。实际整服 CPU 和 TPS 需另行实测。
- 隔离 BDS 的 `tests/smoke_server.py` 验证原生编码/解码、主命令、新 SQLite 格式及停服；旧格式拒绝由单元测试覆盖。不验证最终画面；实机按 [客户端验收清单](tests/CLIENT_SMOKE.md) 检查。
