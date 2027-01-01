# Bananos-DOS

## 1.0.1 国区版

- 选游戏页支持中文文件名，重复指向同一文件的路径只显示一次。
- 默认输出 60 FPS，运行时请求 CPU 性能模式，退出后恢复调频策略。遇到延迟时会跳过部分画面提交。
- 内置程序生成的 Pocket.sf2。可在应用目录放置自己的 User.sf2，或在 bananos-dos.conf 指定 dosbox_pure_midi。游戏也要支持并选择 MIDI 输出。
- 从测试版转入正式版时，应用目录从 bananos-dos-test 变为 bananos-dos。游戏内存档共用 /data/saves，独立即时档及个人配置请先备份，再按需复制 states/、bananos-dos.conf 和 User.sf2。


BananaOS（Anbernic RG DS / RG DS Plus 双屏掌机）上的 **DOS 模拟器**，做成商店应用：
上屏玩 DOS 游戏，下屏是触摸键盘、触摸板与鼠标键。核心是 `libretro` 版的 **DOSBox Pure**，
宿主是 Bananos-PC98 抽出来的通用 libretro 老电脑宿主层。

<img src="app/assets/icon-256.png" alt="BananOS-DOS 图标" width="96">

## 功能

- **双屏**：上屏按比例显示 DOSBox Pure 的输出（文本 80×25 / 640×400、320×200、SVGA……尺寸变了自动适配）；
  下屏是两页触摸键盘（**DOS**：Esc、数字、字母、修饰键、方向键；**F/NAV**：F1–F12、Shift 符号、Ins/Del/Home/PgUp/PgDn、小键盘）、
  触摸板和 **L-Click / R-Click** 鼠标键。
- **游戏库**：从应用图标进入游戏选择列表（上屏列表，下屏 UP / DOWN / PLAY / EXIT 大按钮，也可用十字键 + A/Start）；
  安装后在 BananaOS 主菜单的 **DOS** 机种里直接选游戏，用的也是本应用（见下面「与系统自带 DOS 的关系」）。
- **游戏格式**：`zip`（DOS 游戏压缩包，不必解压）、`.dosz`、光盘 `iso chd cue ins`、软盘 / 硬盘镜像
  `img ima vhd`、`.m3u / .m3u8` 列表、DOSBox `.conf`；支持子目录。
- **不用 BIOS**：DOSBox Pure 自带 DOS 环境（HLE），直接开机。MT-32 ROM、SoundFont（`.sf2`）之类可选文件放应用目录（`bios/`）。
- **即时存档 9 槽、BMP 截图、帧率显示、快进**。
- **存档互通**：游戏写回磁盘的内容存到 `/data/saves/<zip 名>.pure.zip`，和 BananaOS 原来自带的 DOSBox Pure 同一位置、同一种格式，
  两条路径的存档通用；游戏原压缩包不会被改动。
- **设置**：`bananos-dos.conf` 写 DOSBox Pure 的核心选项（`dosbox_pure_*`，如 `dosbox_pure_cycles`、`dosbox_pure_memory_size`、
  `dosbox_pure_mouse_speed_factor`），默认只设了音频采样率 `44100`、鼠标模式 `true` 和 `dosbox_pure_menu_time = 0`（游戏退出后直接离开应用）。

## 按键

手柄（对应 DOSBox Pure 默认的键盘预设；有自动映射的游戏按核心自带映射走）：

| 手柄 | DOS |
|---|---|
| 十字键 / 左摇杆 | 方向键 |
| Start | Enter |
| Select | Esc |
| X | Space |
| Y | 左 Shift |
| B | 左 Ctrl |
| A | 左 Alt |
| L / R / L2 / R2 | 1 / 2 / 3 / 4 |

按住 **F（Mode）**：

| F + | 作用 |
|---|---|
| Start | 退出（存档写回 `/data/saves/`） |
| R / L | 存 / 读即时档 |
| 十字键上 / 下 | 切换即时档槽位 1..9（有提示） |
| X | DOSBox Pure 自己的菜单（它的 L3）：开始菜单、换盘、核心选项、屏幕键盘 |
| Select | 截图到 `/data/screenshots/dos-*.bmp` |
| B | 显示 / 隐藏底屏键盘 |
| Y | 底屏帧率显示 |
| R2（按住） | 快进 |

底屏触摸：

- 上半部分（前 5 行）是触摸键盘，右侧页签切换两页：**DOS**（字母、数字、常用键、方向键）、**F/NAV**（功能键、Shift 符号、导航键、小键盘）。
- 下半部分左侧是**触摸板**：拖动移动鼠标，轻点 = 左键单击；右侧 **L-Click / R-Click** 按钮是鼠标左右键。
- 游戏选择界面下屏的 **UP / DOWN / PLAY / EXIT** 按钮可直接点按。

## 如何游玩

1. **安装**：在掌机商店安装 **BananOS-DOS**（应用货架会出现图标；主菜单的 **DOS** 机种改用本应用启动）。
   离线或手动安装：把 Releases 里的 `bananos-dos-版本-aarch64.zip` 解压到 `/data/store/apps/`，然后执行
   `sh /data/store/apps/bananos-dos/install.sh`。
2. **放游戏**：把 DOS 游戏放到 `/data/roms/dos/`，可以有子文件夹。游戏保持压缩包（zip）：解压出来的文件夹会让货架把里面
   每个程序都列成游戏，所以请放 `zip`。
3. **启动**：
   - 从应用图标进入：上屏列出找到的游戏，十字键选，**A / Start**（或下屏 **PLAY**）开始，**B / EXIT** 退出选择。
   - 或从主菜单 **DOS** 机种里直接选游戏。
4. **首次启动**：DOSBox Pure 的启动菜单会列出压缩包里的程序，选游戏的主程序（不是 `SETUP` / `INSTALL`），
   它会记住选择，下次直接进游戏；需要安装的游戏就在这个菜单里先跑安装程序。菜单本身用十字键选、**Start**（= Enter）确认。
5. **游戏中**：用底屏虚拟键盘、触摸板与鼠标键操作，或用手柄映射；随时 `F + R/L` 存读档、`F + X` 开核心菜单、`F + Start` 退出。

## 与系统自带 DOS 的关系

BananaOS 镜像里原来就有 `[dos]` 机种（由 RetroArch + DOSBox Pure 启动）。如果卡上已有自定义 `[dos]`，保留原有启动设置，仍可从应用入口选择游戏。其余情况下安装 Bananos-DOS 时，`install.sh` 只在卡上的
`/data/banana/systems.conf` 里给 `[dos]` 写一个启动器（`run = sh <应用目录>/launch.sh %ROM%`），其它键（名称、扩展名、文件夹、
`aliases`、性能档）都沿用镜像；卸载时删掉这一个键，DOS 机种自动回到自带的启动器。存档（`/data/saves/*.pure.zip`）两边共用。

## 存放位置

| 内容 | 路径 |
|---|---|
| 程序与设置 | `/data/store/apps/bananos-dos/`（`bananos-dos.conf`、`states/` 更新和卸载都保留） |
| 游戏 | `/data/roms/dos/` |
| 游戏存档 | `/data/saves/<zip 名>.pure.zip`（与系统自带 DOSBox Pure 共用） |
| 即时存档 | `/data/store/apps/bananos-dos/states/<游戏名>.slot1..9` |
| 截图 | `/data/screenshots/dos-YYYYmmdd-HHMMSS.bmp` |
| 日志 | `/data/banana/logs/bananos-dos/bananos-dos.log`（上一次保留为 `.1.log`） |

## 小提示

- **没有声音**：启动时声卡若被别的程序占着，日志会写 `audio not open yet, will keep retrying`，程序每秒重试并在空闲后自动出声。
- **鼠标太快 / 太慢**：在 `/data/store/apps/bananos-dos/bananos-dos.conf` 取消注释 `dosbox_pure_mouse_speed_factor = 1.5` 改数字；
  `dosbox_pure_cycles = max` 让模拟 CPU 跑满（默认 `auto` 按游戏年代调速，90 年代后期的 3D 游戏在 RK3568 上可能偏慢）。
- **鼠标模式**：保持 `dosbox_pure_mouse_input = true`（Auto：相对移动 + 鼠标左右键）。不要改成 `pad`，那个模式不认
  L-Click / R-Click 按钮。
- **返回 DOSBox Pure 菜单**：`F + X`（核心的 L3）；换盘、改核心选项、看它的屏幕键盘都在那里。
- **性能档**：游戏从主菜单 DOS 机种启动时是 `perf = performance`（镜像自带的值）。

## 致谢与许可

- 模拟器核心是 [DOSBox Pure](https://github.com/libretro/dosbox-pure)（libretro 版，GPL-2.0）。
- 本项目宿主与打包脚本 GPL-2.0-or-later；第三方组件许可见 [THIRD_PARTY.md](THIRD_PARTY.md)。
- 不包含任何游戏本体或 DOS 系统文件。
