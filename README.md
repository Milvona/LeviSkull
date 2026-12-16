# LeviSkull

LeviSkull 是一个 LeviLamina 服务端插件。用 `/sk` 获取 Java、Bedrock 或 Persona（角色创建器）头颅，可放在地面、墙面、盔甲架和物品展示框上，也可戴在玩家头上。**默认无需客户端模组或额外资源包。**

| 插件 | 平台 | LeviLamina | Bedrock 服务端 | 协议 |
| --- | --- | --- | --- | --- |
| 0.0.1 | Windows x64 | 26.60.14 | 1.26.60.6 | 2225 |

## 安装

1. 停服，将发布包中的 `mods/LeviSkull/` 解压到服务端根目录，确认 `mods/LeviSkull/` 下有 `LeviSkull.dll` 和 `manifest.json`。不要同时加载其他注册 `/sk` 的插件。
2. 启动服务端，在控制台执行 `sk help`。使用 OP 账号进服，留出一个背包空位，输入 `/sk` 领取自己的头颅。

只有 `/sk avatar head` 头部预览需要遮罩包。要启用它，请将 `optional/LeviSkullHeadMask.mcpack` 加入目标世界的资源包栈，设置 `texturepack-required=true`，再让玩家重连。领取和展示 Persona 头颅不需要此包。

## 指令

`<参数>` 必填，`[参数]` 可选。昵称含空格时用双引号，例如 `/sk bedrock "Alex Lee"`。昵称与子命令重名时也用 `bedrock` 指定。

| 指令 | 用途 |
| --- | --- |
| `/sk`、`/sk <在线玩家名>` | 领取自己或在线玩家的 Bedrock 头颅 |
| `/sk bedrock [Xbox 昵称]` | 优先查找在线玩家，离线查询需单独开启 |
| `/sk java <用户名>` | 领取 Java 玩家头颅，无需玩家在线 |
| `/sk texture <哈希或 Mojang URL>` | 按 Java 皮肤材质领取头颅 |
| `/sk avatar [在线玩家名]` | 预览全身外观，持续 60 秒，仅自己可见，不写入存档 |
| `/sk avatar give [在线玩家名]` | 领取 Persona 头颅；省略玩家名时优先使用当前预览，否则使用自己的外观 |
| `/sk avatar head [在线玩家名]` | 切换到头部预览；将 `head` 换为 `full` 切回全身 |
| `/sk avatar original [在线玩家名]` | 用原始皮肤 ID 预览；将 `original` 换为 `named` 可对比独立预览 ID 的效果 |
| `/sk avatar rejoin` | 执行后在 60 秒内重连，采集自己的当前外观 |
| `/sk avatar clear` | 清除预览和等待中的采集请求 |
| `/sk help` | 查看当前权限可用的指令 |

发放成功后背包立即同步。若提示“已发放”但同步失败，重连即可，无需重复领取。

## 展示效果与限制

- 支持 Java 64×64 PNG、在线 Bedrock 64×64 或 128×128 普通皮肤及 Persona 快照。离线 Bedrock 模型仅支持地面和墙面。
- 保留皮肤透明度，地面和墙面的透明区域可能露出原版 Steve 头颅。
- 站立时，其他玩家能看到佩戴效果；佩戴者和同连接的分屏玩家仍看到原版头盔。盔甲架支持 13 种姿势，普通和荧光展示框支持六个安装面和八档旋转。

## 配置与数据

配置位于 `mods/LeviSkull/data/`，修改后重启服务端。

- **权限**：默认仅 OP 可用。要开放普通指令，在 `command-access.json` 写入 `{"allow_members":true,"allow_member_persona":false}`。两个值都设为 `true` 才向普通玩家开放 Persona 指令。配置无效时仍仅限 OP。
- **离线查询**：默认关闭。创建空文件 `bedrock-offline.enabled` 开启。仅当 `/sk bedrock` 指定的玩家不在线时，插件才将昵称发送给 Geyser 查询 XUID，再向 Minecraft 服务获取公开模型。该模型可能与当前外观不同。
- **存档**：首次启动创建 `leviskull.sqlite3`。不读取旧库或旧物品标签，请用 `/sk` 重新领取，不要将旧库改名替换新库。

## 从源码构建

在 Windows x64 上安装 MSVC、Windows SDK、LLVM（clang-cl、clang-format）和 xmake 3.x，在仓库根目录用 PowerShell 7 执行：

```powershell
./scripts/workspace.ps1 Check   # 格式检查和单元测试
./scripts/workspace.ps1 Build   # 编译插件
./scripts/workspace.ps1 Bench   # Release 微基准
./scripts/workspace.ps1 Pack    # 构建发布 ZIP、可选遮罩包和 SHA-256 校验文件
```

默认输出到同级目录 `../LeviSkull-local/`：插件在 `bin/LeviSkull/`，发布包在 `dist/`。可用 `LEVISKULL_WORKSPACE` 指定源码树外的目录。画面验证见[客户端验收清单](docs/CLIENT_SMOKE.md)。

## 许可证

[LeviSkull](https://github.com/Milvona/LeviSkull) 采用 [GNU GPL 第 2 版](LICENSE)（仅第 2 版，`GPL-2.0-only`）。EnderSkull、GeyserMC 等组件的原始许可和署名见[第三方声明](THIRD_PARTY_NOTICES.txt)。
