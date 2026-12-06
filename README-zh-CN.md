# OpenYAMM

[English](README.md) | 简体中文

OpenYAMM 是 "Open Yet Another Might and Magic" 的缩写：用现代 C++ 重写的《魔法门 VI》《魔法门 VII》《魔法门 VIII》，
灵感来自 MMMerge，引擎最初以《魔法门 VIII》为起点。

它使用原版游戏数据，配上高清美术、3D 怪物、全新界面、现代渲染与体验改进。

![翡翠岛附近的一条船与它的倒影](res/showcase/world-emerald-island.webp)

## 状态

《魔法门 VI》《VII》《VIII》三作均可通关，并支持在三作之间跨大陆旅行。已支持 Windows、Linux、Android、
macOS 和 iOS。

三作共用战斗、法术、对话、任务、物品栏、队伍状态与存档系统。开发仍在进行，持续处理玩法兼容、
细节打磨、工具链与编辑器。

把《魔法门 IX》重建为第四块大陆的工作正在进行，尚未进入发行版。

## 特性

- 三作全部使用 3D 动画怪物与 NPC
- 高清贴图、物品、装备、头像与界面背景
- 混合地形、草地、全新天空、雨雪天气
- 水面反射、光照贴图、阴影、3D 装饰物
- 全新法术与命中特效
- 全新 HUD、菜单、物品栏、对话与日志界面
- 实时与回合制战斗，每名队员可设战斗指令
- 敌人血条、浮动伤害数字、队伍恢复指示
- 界面支持英语、捷克语、德语、西班牙语、法语、波兰语、俄语和中文
- 可选的 MAW 规则集
- Android 触屏操作与情境动作

## 截图

### 世界

**新索皮格（New Sorpigal）**

![俯瞰新索皮格](res/showcase/world-new-sorpigal.webp)

**黄昏的匕首伤岛**

![红色晚霞下匕首伤岛的棕榈树与茅屋](res/showcase/world-dagger-wound.webp)

**冰封高地的雪**

![冰封高地小镇上飘落的雪](res/showcase/world-frozen-highlands.webp)

<details>
<summary>更多世界</summary>

**自由港（Free Haven）**

![自由港与它的港口](res/showcase/world-free-haven.webp)

**影塔（Shadowspire）**

![灰天下影塔的城区](res/showcase/world-shadowspire.webp)

**渡鸦岸与它的水晶**

![渡鸦岸正中的红色水晶](res/showcase/world-ravenshore.webp)

</details>

### 战斗

**龙沙的红龙与翼龙**

![火球在飞行的红龙旁炸开，地面上还有一只翼龙](res/showcase/combat-dragon.webp)

**布拉卡达沙漠中砸向两个泰坦的流星雨**

![石拱门前两个泰坦周围落下的流星](res/showcase/combat-titans.webp)

**穿透哥布林群的闪电束**

![闪电束击中哥布林与哥布林萨满，带血条与伤害数字](res/showcase/combat-goblins.webp)

### 界面

**物品栏**

![大法师的物品栏与纸娃娃](res/showcase/ui-inventory.webp)

**法术书**

![法术书的火系魔法页](res/showcase/ui-spellbook.webp)

**战斗指令**

![战斗指令窗口，含一条焚化指令及其条件](res/showcase/ui-battle-orders.webp)

<details>
<summary>更多界面截图</summary>

**创建队伍**

![含属性、技能与纸娃娃的创建队伍界面](res/showcase/menu-party-creation.webp)

**主菜单**

![主菜单](res/showcase/menu-main.webp)

**选择起始大陆**

![以恩洛斯、安塔加里奇、贾达梅和切迪安作为起始大陆](res/showcase/menu-continents.webp)

**快速参考**

![显示队伍等级、生命、法力、攻击与技能的快速参考](res/showcase/ui-quick-reference.webp)

**队伍携带的卷轴**

![从底部栏打开的卷轴列表](res/showcase/ui-scrolls.webp)

**休息**

![带沙漏的休息界面](res/showcase/ui-rest.webp)

**对话**

![《魔法门 VIII》开头与 S'ton 的对话](res/showcase/ui-dialogue.webp)

</details>

### 《魔法门 IX》重建（进行中）

**约加德（Thjorgard）**

![约加德市政厅前的石板广场](res/showcase/mm9-thjorgard.webp)

**约加德的骷髅战士**

![约加德街道上被火球击中的骷髅战士](res/showcase/combat-mm9-skeletons.webp)

**德兰汉姆的旅店**

![德兰汉姆旅店吧台后的店主](res/showcase/mm9-drangheim-inn.webp)

### Android

<details>
<summary>Android 截图</summary>

**触屏操作**

![新索皮格中的 Android 玩法与触屏操作](res/showcase/android-gameplay.webp)

**商店交互**

![触屏选定目标与商店交互按钮](res/showcase/android-shop.webp)

**NPC 交互**

![NPC 目标高亮与对话按钮](res/showcase/android-npc.webp)

</details>

## 资源

开发期资源从以下目录加载：

```text
assets_dev/
```

默认的开发目录结构：

```text
assets_dev/
  engine/             共享表、脚本与表现层
  worlds/mm6/         各世界自己的地图与表现层
  worlds/mm7/
  worlds/mm8/
```

运行期包可以 ZIP 压缩包形式放在：

```text
assets/
```

引擎保留实用的原版资源格式，例如 TXT 玩法表、BMP 风格美术资源、WAV 音效、MP3/FLAC 音乐与 OGV 视频；
旧的归档与视频容器格式在运行时会被替换。

运行期资源与预构建的 Android 精灵图仓库直接存在 Git 里，因此普通 clone 就能针对 `assets_dev` 构建并启动，
CI 也能在没有纹理编码、不依赖 Git LFS 的情况下打包 Android。无损精灵源、生物母库、原始导出与编辑器资源
属于可选的本地创作数据，见[资源存储与可选审查工具](tools/ASSET_STORAGE.md)。
《魔法门 IX》的世界数据目前只在本地，不包含在便携式检出中。

## 构建

引擎使用 C++20、SDL3、bgfx、PhysicsFS、FFmpeg 与 Lua。玩法表是制表符分隔的文本，场景与界面布局用 YAML。

macOS 与 iPhone/iPad 原生构建（Metal 渲染器、`.app` 包、iOS 触屏界面）见
[为 macOS 与 iOS 构建](BUILDING-APPLE.md)。

依赖要求：

- CMake 3.22 或更新
- 支持 C++20 的编译器
- Git 与 Python 3.11 或更新
- 所在平台的常规原生构建工具

CMake 会自行拉取并构建项目依赖，包括 Lua 5.4，不需要另外安装系统 Lua 开发包。

配置与构建：

```sh
cmake -S . -B build
cmake --build build --target openyamm -j25
```

运行：

```sh
./build/game/openyamm
```

构建测试：

```sh
cmake --build build --target openyamm_unit_tests -j25
./build/tests/openyamm_unit_tests
```

地图编辑器 Map Studio（`openyamm-studio/`）在自己的目录树中构建，见它的 [README](openyamm-studio/README.md)：

```sh
openyamm-studio/build.sh
```

## 可视化检查

可重复的可视化检查见[桌面运行与原生截图巡游](tools/RUN_GAME.md)。游戏可以通过 bgfx 直接保存 PNG（含 HUD），
Wayland 与 X11 都支持。可用调试控制台命令 `screenshot [name]`、启动时的截图参数，或用 YAML 巡游在一次运行中
拍下多个机位。现成的 MM6/MM7/MM8 水面机位在 [`tools/screenshot_tours/`](tools/screenshot_tours/)。

## 发行与更新

发行版由 [Packages](https://github.com/pjasicek/openyamm/actions/workflows/packages.yml) 工作流在推送 `vX.Y`
标签后构建、检查、签名并发布（需一次批准），发到 `https://jasicek.net/openyamm/` 与 GitHub Releases；
详见[发行](packaging/RELEASE.md)与[增量更新](packaging/UPDATER_PLAN.md)。每次推送 `main` 都会构建并检查同样的包，
但不发布。

玩家下载的是一个很小的包：`OpenYAMM-X.Y-windows-x64.zip`、`OpenYAMM-X.Y-linux-x64.tar.gz`（任意 glibc 2.35
或更新的发行版；其余依赖都静态链接进游戏）或 Android APK。首次启动会下载游戏内容，之后游戏自行更新，
只下载发生变化的资源包。

在 Windows 与 Linux 上，存档、`settings.ini` 和 `openyamm.log` 就在解压目录里、与游戏同级，更新不会动它们；
Android 上它们在应用的外部存储里。`settings.ini` 只保存玩家改过的值，其余设置跟随游戏默认值，
包括后续版本改动过的默认值。读取界面可以从别的安装目录导入存档，也能打开数据目录。每次运行都会重写
`openyamm.log`，所以启动失败或崩溃可以在没有控制台的情况下定位；无头命令不保留日志文件。

## Nintendo Switch

Switch 版是一个 homebrew NRO，本身不带游戏内容：首次启动会从其他平台所用的同一个签名通道下载。

### 安装

1. 把 release 里的 `openyamm-switch.zip` 解压到存储卡，解压后应同时存在
   `SD:/switch/openyamm/OpenYAMM.nro` 与 `SD:/switch/openyamm/runtime/shaders/`。里面的 shader 是编译好的
   二进制（`essl/*.bin`），**只拷一个 NRO 是起不来的**。
2. 用 **title takeover** 方式进入 homebrew 菜单：在 HOME 主界面上**按住 R 不放**，再点一个已安装游戏的
   图标。不要直接点相册进入——那是 applet 模式，只剩约 100 MB 内存，加载内容时就会耗尽。
3. 启动 OpenYAMM。若尚未安装内容，首次启动会打开下载窗口，把 211 个包下载到 `assets/`（约 5.9 GB），
   因此主机需要联网，存储卡也要先留出足够空间。
4. 开始游戏。之后每次启动直接进游戏。卡装好并且成功跑过一次后，在 `settings.ini` 里设置
   `[logging] enabled=false` 关掉逐帧写盘；关掉的代价见下文[日志](#日志)。

```text
SD:/switch/openyamm/
  OpenYAMM.nro        本版本
  runtime/shaders/    146 个编译好的 ESSL shader，随 zip 一起提供
  assets/             游戏内容，首次启动时安装
  settings.ini        首次运行时生成
  openyamm.log        本次运行的日志，每次启动重写
```

### 更新

`Settings > Updates > Check Now` 检查的是两件不同的事，因为构建与内容是两条独立的发布线：

- 本 port 自己的构建，来自它的 GitHub releases：下载新的 NRO，下次启动时由程序替换自己；
- 游戏内容，来自上游的签名通道：只下载卡上缺失或已变化的包。

比当前构建更新的内容无法挂载，因此不会提示。直接用新的 `OpenYAMM.nro` 覆盖旧的也可以。

游戏内更新只替换 `OpenYAMM.nro`，因为 shader 放在它旁边的 `runtime/` 里。若某个版本的说明写明 shader
有变化，就把新的 `openyamm-switch.zip` 也解压覆盖过去。

发行版包含 MM4+MM5（Xeen）、VI、VII、VIII，即六世界、五大陆。预览世界（Hesper）会为城镇传送门加上
"世界之网"页；用一个空文件开启：

```text
SD:/switch/openyamm/preview_worlds.on
```

或在 `settings.ini` 的 `[gameplay]` 节写 `include_preview_worlds=1`，然后 Check Now。那会多下载 61 个包
（约 0.8 GB，总计 6.65 GB）。页面上的星球仍需在游戏内各自解锁。

### 日志

每次运行会写 `openyamm.log`、`bootstrap.log` 与 `exit-trace.log`。逐帧探针在存储卡上是真实的写入，
因此可以在 `settings.ini` 里把整套关掉：

```ini
[logging]
enabled=false
```

`enabled=false` 时不会生成任何日志文件，启动失败或内容下载失败也就没有现场可供诊断。
建议卡装好、成功跑过一次之后再关；要反馈问题时先把它打开。

### 已知问题

- 安装需要联网：`assets/` 为空且没有网络时无法启动。
- 切换世界后旧世界的贴图仍留在驱动池里。第一个世界加载正常；切换到另一个世界后再跳过过场动画，
  可能耗尽显存并崩溃。

## 常用 CMake 选项

```text
OPENYAMM_BUILD_TOOLS=ON       Build asset and data tooling
OPENYAMM_BUILD_TESTS=ON       Build unit tests
OPENYAMM_DEV_ASSETS_DIR=...   Override the development asset directory
OPENYAMM_USE_SYSTEM_SDL3=ON   Use an installed SDL3 package
```

## 仓库结构

```text
engine/             共享运行时系统
game/               游戏应用与玩法系统
core/               游戏与 Map Studio 共用的代码（地图格式、场景、碰撞、地图构建）
tools/              资源烘焙、可复用的审查应用与开发工具
tests/              单元与回归测试
assets_dev/         开发期资源根目录
assets_cooked/android/sprites_new/  预构建的 Android 生物 GPU 包
assets_source/      可选创作母库（本地；部分二进制可用 LFS）
assets_editor_dev/  可选的本地编辑器资源根目录
level_generation/   可选的本地生成项目（不纳入 Git）
reference/          本地行为/数据参考（不纳入 Git 与 LFS）
res/                README 截图
```

## 许可证

除特别说明外，OpenYAMM 自有源代码、构建脚本、测试与文档采用
**GNU General Public License 第 3 版或更新版本**（`GPL-3.0-or-later`）授权。
Copyright (C) 2026 Petr Jasicek (pjasicek)。

完整许可证见 [LICENSE](LICENSE)，署名与适用范围见 [COPYRIGHT](COPYRIGHT)。
分发者必须保留适用的版权声明，并按 GPL 要求提供对应源代码。OpenYAMM 不提供任何担保。

第三方依赖保留各自的许可证。原版《魔法门》资源、导入的游戏数据及其转换或修复版本不属于 OpenYAMM
代码许可证的覆盖范围；分发它们需要从各自权利人处取得相应授权。

## 致谢

OpenYAMM 建立在本社区多年的工作与研究之上，感谢：

- OpenEnroth 开发团队
- Rodril 以及所有 MMMerge 贡献者
