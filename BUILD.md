# Bananos-DOS 构建说明

BananaOS 商店应用 **Bananos-DOS**：一个通用 libretro 老电脑宿主（`host/bananos_dos.cpp`）+ DOSBox Pure
libretro 核心（`third_party/dosbox-pure`）。宿主层（双屏 DRM/KMS 显示、ALSA 音频、evdev 手柄与触摸、
640×480 逻辑画布与 Spleen 字体、游戏选择器）来自 Bananos-PC98 的 `kairo98_linux.cpp`，libretro 前端
（核心加载、环境回调、XRGB8888 画面、两页 DOS 虚拟键盘、触摸板鼠标、即时档、截图）是本项目新写的。

```
third_party/dosbox-pure/   DOSBox Pure 源码（libretro 上游 e39497e7c2a32c67c26e6598dd14f6d58c384bfd 快照）
third_party/spleen/        Spleen 8×16 点阵字体
third_party/alsa-min/      ALSA 最小声明 + 链接桩（只编成 libasound.so.2 供链接）
third_party/drm/           DRM/KMS uapi 头文件
host/bananos_dos.cpp       宿主：显示 / 声音 / 输入 / libretro 前端 / 虚拟键盘 / 选择器
tools/build-arm.sh         交叉编译宿主 + 核心（aarch64）
tools/build-core.py        编译 DOSBox Pure 核心（113 个编译单元，并行）
tools/pack-app.sh          打 Store / Release 包 dist/bananos-dos-<version>-aarch64.zip
tools/make-icon.py         生成 app/assets/icon-256.png 与 icon.png
app/                       设备上 /data/store/apps/bananos-dos/ 的模板
```

## 掌机目标（aarch64-linux-gnu，Zig 交叉）

工具链：Zig 0.15.2（`../.workbuddy/toolchains/zig-x86_64-windows-0.15.2/zig.exe`）。
所有编译单元都直接调 Zig，不依赖 make / CMake（本机 PATH 里没有）。

```sh
export ZIG=../.workbuddy/toolchains/zig-x86_64-windows-0.15.2/zig.exe
sh tools/build-arm.sh
```

`build-arm.sh` 做三件事：

1. 链接桩：`zig cc -target aarch64-linux-gnu.2.28 -shared -Wl,-soname,libasound.so.2 ... alsa_stub.c
   -o build-arm/libasound.so`（文件必须叫 `libasound.so` 才能被链接，SONAME 仍是 `libasound.so.2`）。
2. 宿主：`zig c++ -target aarch64-linux-gnu.2.28 -O2 -std=gnu++17 ... host/bananos_dos.cpp
   build-arm/libasound.so -ldl -lpthread -o build-arm/bananos-dos`。
3. 核心：`zig python tools/build-core.py`，对每个源文件用
   `zig c++ -target aarch64-linux-gnu.2.28 -O2 -DNDEBUG -fno-ident -DPAGESIZE=4096 -mcpu=cortex_a55
   -std=gnu++11 -fomit-frame-pointer -fexceptions -Wno-address-of-packed-member -Wno-format -Wno-switch
   -Wno-psabi -fpic -fvisibility=hidden -ffunction-sections -D__LIBRETRO__ -Iinclude -D_FILE_OFFSET_BITS=64
   -pthread -c` 编译，再 `-shared -Wl,--gc-sections -Wl,--strip-all -lpthread` 链接。

注意：

- **`-mcpu=cortex_a55`（下划线）**：写成 `cortex-a55` 会报 `unknown CPU: 'cortex'`。
- Zig 在 Windows 下并行编译偶发 `failed to create path ... AccessDenied`，`build-core.py` 对这种错误自动重试
  （最多 4 次，退避 0.3~0.9 s），其它错误直接失败；`JOBS` 环境变量可调并行度（默认 4）。
- `ZIG_GLOBAL_CACHE_DIR` / `ZIG_LOCAL_CACHE_DIR` 默认放在 `build-arm/zig-cache`、`build-arm/zig-local`。
- 核心在 aarch64 上启用 DOSBox 的 dynarec（`include/config.h` 按 `__aarch64__` 自动打开）。
- 核心的 `Makefile` 不用：它按宿主 `uname` 猜目标、用宿主 `strip`、带宿主 CPU flag。

产物（2026-12-23 构建）：

| 文件 | 大小 | 说明 |
|---|---|---|
| `build-arm/bananos-dos` | 8,639,672 B | ELF64 AArch64 EXEC，`NEEDED` = `libasound.so.2 libm.so.6 libpthread.so.0 libc.so.6 libdl.so.2`，最高 `GLIBC_2.27`，解释器 `/lib/ld-linux-aarch64.so.1`，无 RPATH |
| `build-arm/dosbox_pure_libretro.so` | 3,420,016 B | ELF64 AArch64 DYN，`NEEDED` = `libm.so.6 libpthread.so.0 libc.so.6 libdl.so.2`，最高 `GLIBC_2.27` |

sha256：

```
963744c6239d5fa1674244c6553be9f697a2c975f95e4f628e3a5518fd363765  bananos-dos
bf2137686e8453ad8e454a9481c7adcd177249007eb77b7c122d392e18125915  dosbox_pure_libretro.so
```

## 宿主 `host/bananos_dos.cpp`

契约见 BananaOS `docs/EMULATORS.md`：

- 显示：`/dev/dri/card0` 取 master，两块 DSI（顶屏 `BANANA_TOP`，默认 `DSI-2`，底屏另一块），每块三个
  dumb buffer，legacy `PAGE_FLIP`（失败退回 `SETCRTC`），退出恢复原 fb 并 `DROP_MASTER`。
  顶屏 XRGB8888 画面按比例最近邻放大（`draw_frame_xrgb`，每帧先清屏——DOSBox Pure 的帧尺寸会在文本 /
  VGA / SVGA 之间变）；底屏 640×480 逻辑画布：两页虚拟键盘（`DOS`、`F/NAV`）+ 触摸板 + L-Click / R-Click + 页签。
- 声音：ALSA `default` 44.1 kHz S16 LE 立体声，环形缓冲 + 写线程，失败每秒重试；核心选项
  `dosbox_pure_audiorate` 默认设成 `44100`（`bananos-dos.conf` 可改，但 ALSA 固定 44.1 kHz）。
- libretro：`dlopen` 核心；环境回调提供日志、`SET_PIXEL_FORMAT`（只接受 XRGB8888）、键盘回调
  `RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK`、系统/存档/资源目录、`GET_VARIABLE`（我们在 `bananos-dos.conf`
  里设的 `dosbox_pure_*` 选项，没设的由核心用自带的默认值，走 legacy `SET_VARIABLES` 路径）、
  `GET_PERF_INTERFACE`、`GET_FASTFORWARDING`、`SET_SYSTEM_AV_INFO`（**帧率随核心的模拟视频模式变**：
  文本/400 线模式 70.09 Hz、480 线模式 60 Hz……主循环每帧读 `g_fe.fps` 重新定速）、`SET_GEOMETRY`、
  `SET_MESSAGE` / `SET_MESSAGE_EXT`、`SHUTDOWN`（置 `g_quit`）。`GET_HW_RENDER` 不提供 → 核心软件渲染
  （Voodoo 走软件）。
- 输入：
  - 手柄：`rocknix-singleadc-joypad` evdev 只读不 grab，映射到 `RETRO_DEVICE_ID_JOYPAD_*`，左摇杆到
    `RETRO_DEVICE_ANALOG` 左轴。核心按 DOSBox Pure 的按键预设把 pad 映射到键位（默认预设：
    十字键=方向键，Start=Enter，Select=Esc，X=Space，Y=Shift，B=Ctrl，A=Alt，L/R/L2/R2=1/2/3/4；
    完全对应核心自带的 `PRESET_GENERICKEYBOARD`），有自动映射的游戏（`dosbox_pure_auto_mapping`）由核心自行处理。
  - 底屏触摸：evdev MT 协议 B，键盘按键直接走键盘回调（`RETROK_*`）；触摸板拖动=相对鼠标
    （累加进 `g_fe.mouse_dx/dy`，核心每帧经 `RETRO_DEVICE_MOUSE` 取一次，`after_run()` 清零），轻点（<0.3 s
    且移动 <5 px）= 一帧左键，L-Click / R-Click 按钮 = `RETRO_DEVICE_MOUSE` 左右键。同时给出
    `RETRO_DEVICE_POINTER` 绝对坐标（`g_fe.pointer_x/y`、`pointer_down`），但 `bananos-dos.conf` 默认
    `dosbox_pure_mouse_input = true`（Auto），核心只用相对移动 + 鼠标键；**不要设成 `pad`**，那个模式不绑鼠标键。
  - 热键（按住 F / Mode）：Start 退出、R/L 存/读即时档、十字键上/下换槽、X 送核心 `JOYPAD_L3`
    （DOSBox Pure 自己的菜单：开始菜单、换盘、核心选项、屏幕键盘）、Select 截图、B 开关键盘、Y 帧率、
    R2 按住快进（`GET_FASTFORWARDING` + 每帧多跑 3 次 `retro_run`）。
- 存档：`GET_SAVE_DIRECTORY` 指向 `/data/saves`（存在 `/data` 时），与 BananaOS 的 RetroArch + DOSBox Pure
  同一个位置、同一种 `<zip 名>.pure.zip`，两条路径的存档互通。核心按内容路径用 libc 写文件，不需要 VFS 接口。
- 即时档：`<data>/states/<游戏名>.slot1..9`（`retro_serialize` 单文件），`serialize_size` 为 0 时提示失败。
- 选择器：不带游戏参数启动时扫描 `/data/roms/dos /data/roms/msdos /data/roms/ms-dos /data/roms/pc /roms/dos`
  （`BANANOS_DOS_ROMS` 冒号分隔可覆盖），最多 3 层子目录，扩展名 `zip dosz iso chd cue ins img ima vhd m3u m3u8 conf`；
  上屏列表，下屏 UP / DOWN / PLAY / EXIT 大按钮，十字键 + A/Start/B 同样可用。
- 信号：`SIGINT/SIGTERM/SIGHUP/SIGUSR1` → 退出循环 → `unload_game`（核心写回 `.pure.zip`）→ 释放显示，退码 0。
- 命令行：`bananos-dos [game] [--data DIR] [--core PATH] [--states DIR] [--screenshots DIR] [--log PATH]
  [--no-audio] [--headless] [--frames N] [-h]`。
- 日志（10 秒一行）：`bananos-dos: t=..s fps=.. avg=..: run=.. draw=.. submit=.. audio=.. drop=..`；
  启动行：`core <名字> <版本> (libretro api N) <路径>`、`audio on (44.1 kHz S16 stereo)`、
  `cpu governor ...`、`started <game> (fps=.., sample rate .. Hz, save dir ..)`；核心日志加前缀
  `bananos-dos: core: `，核心消息 `bananos-dos: core message: `，改帧率 `bananos-dos: core sets WxH @ .. Hz`。

### Windows 冒烟（可选，验证核心本身）

临时用 Zig 把同一份核心源码编成 x86_64 Windows DLL，再用一个只实现最小回调的 libretro 前端跑
`test.zip`（内含 `GAME.COM`：INT 21h AH=09 打印 `HELLO FROM DOS$`）并注入一次 Enter 选择启动菜单：
日志 `PUREMENU → DOSBOX → GAME → PUREMENU`，`av: 640x400 fps=70.09 rate=44100`，
240 帧产出 `video_calls=240 dupes=0 size=640x400 nonblack=13128/256000 audio_batches=240 audio_frames=151013`，
截图可见 `HELLO FROM DOS`。这只验证核心；aarch64 宿主需在掌机上验证。

## 应用（Store）模式打包

`app/` 是设备上 `/data/store/apps/bananos-dos/` 的模板，打包后即发布 zip（一个 `bananos-dos/` 根目录）：

- `launch.sh` 入口（`BANANOS_DOS_DATA=$APP`，`--states $APP/states`，核心 `$APP/lib/dosbox_pure_libretro.so`，
  日志 `/data/banana/logs/bananos-dos/bananos-dos.log` 上一次保留为 `.1.log`）
- `install.sh`（Store `post_install`）用 `merge-systems.py` 在卡上的 `/data/banana/systems.conf` 写一个
  `[dos]` 节，只设 `run = sh <APP>/launch.sh %ROM%`——`systems-merge` 按 key 合并，镜像里的 `[dos]`
  （name / ext / aliases / perf / display）都保留，只是启动器换成本应用；`store-remove.sh`（`pre_remove`）
  删掉这一节，`[dos]` 回到镜像自带的 RetroArch + DOSBox Pure
- `VERSION`、`bananos-dos.conf`（核心选项覆盖，默认 `dosbox_pure_audiorate = 44100`、
  `dosbox_pure_mouse_input = true`）、`merge-systems.py`、`assets/icon-256.png`、`assets/icon.png`、
  `LICENSE`、`THIRD_PARTY.md`；Store 保留 `bananos-dos.conf`、`states/`（更新与卸载都保留用户数据）

```sh
sh tools/pack-app.sh        # -> dist/bananos-dos-<version>-aarch64.zip (+ .sha256)
python tools/make-icon.py   # 重新生成 app/assets/icon-256.png 与 icon.png
```

## 已验证 / 待真机验证

已验证：aarch64 交叉编译（宿主 + 核心）、ELF 属性与依赖、Windows 冒烟（核心启动、画面、音频、键盘注入）、
`merge-systems.py` 与 `systems-merge` 的合并结果、安装包结构与权限。

待 RG DS Plus 实机验证：上屏画面刷新与帧率定速（尤其 70.09 → 60 Hz 的切换）、底屏键盘触摸与多点、
触摸板鼠标与 L-Click / R-Click、轻点单击、手柄预设按键与 F 组合热键（含 F + X 核心菜单）、
即时档存取、截图、退出时核心写回 `.pure.zip`、声音输出。
