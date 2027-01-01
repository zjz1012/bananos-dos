## BananOS-DOS 1.0.1 · RG DS / RG DS Plus

在 BananaOS 国区商店搜索 **BananOS-DOS**。将自备游戏 ZIP 放入 `/data/roms/dos/`，从应用列表或 DOS 分类启动。已自定义 DOS 启动器的用户请从应用列表进入。

- 中文文件名显示与重复路径去重，双屏触摸键盘和触摸板。
- 默认 60 FPS，运行时请求 CPU 性能模式，退出时恢复。负载较高时会跳过部分画面提交。
- 新增轻量合成 MIDI 音色库 Pocket.sf2，可在应用目录放入 User.sf2 自定义音色。音乐取决于游戏的音频设置。
- 安装和卸载保留用户自定义的 DOS 启动设置。

从测试版迁移时，游戏内存档继续使用 `/data/saves/`。请保留测试版目录，按需将其中的 `states/`、`bananos-dos.conf` 和 `User.sf2` 复制到 `/data/store/apps/bananos-dos/`，确认存档可用后再清理旧入口。

离线安装包为 `bananos-dos-1.0.1-aarch64.zip`，附 SHA-256 校验文件。离线安装步骤见 README。本包不含游戏。
