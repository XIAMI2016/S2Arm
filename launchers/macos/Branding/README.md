# S2Arm 品牌图标

12-12 维护者换定稿图 `AppIcon-source.jpg`（深色金属圆角方块 + 红蓝玻璃 S），下面三张都由 `make_app_icons.swift` 从它生成，重跑逐字节相同：

- `AppIcon-1024.png`：方块里面的深色区域铺满 1024、不带外描边和透明留边：应用内 `BrandMark` 按连续圆角裁切、网站图标。
- `AppIcon-iOS.png`：同上，512：iPhone / iPad 上 S2Arm 的图标（系统自动裁圆角；iOS 只用 120 / 180 两档，`pack/app_bundle.py write_icons`）。
- `AppIcon-macOS-1024.png`：抠掉浅色底、保留圆角主体和投影的透明图，主体 824 / 1024 居中（macOS 图标网格）：Mac 的 `S2Arm.icns`、Windows / Linux 启动器的 `S2Arm.ico`（`make_ico.py`，16–256 七档）、Linux 窗口与桌面图标。不给图标套形状的系统（旧版启动台、Windows、Linux）原样显示它。

```sh
cd launchers/macos/Branding
swift make_app_icons.swift AppIcon-source.jpg .
python3 make_ico.py AppIcon-macOS-1024.png ../../windows/launcher/App/Assets/S2Arm.ico ../../linux/launcher/App/Assets/S2Arm.ico
```

生成各尺寸系统图标：

```sh
bash launchers/macos/make_icns.sh build/S2Arm.icns
```

`launchers/macos/build_app.py` 将生成的 `S2Arm.icns` 放入应用资源，`CFBundleIconFile` 与应用内 `BrandMark` 均读取它。游戏出包的图标入口 `pack/app_icon.sh` 独立使用每款游戏自己的图标。
