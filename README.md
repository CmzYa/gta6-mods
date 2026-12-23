# GTA 6 模组源码（VODKA / ViceHook）

适用于 **GTA 6**（PC / Xbox 1.0.2.1）的 VODKA 0.6.3 + ViceHook 0.10.0 环境的两个独立 ASI 模组源码。

## 目录

| 目录 | 模组 | 说明 |
|---|---|---|
| `AutoDrive/` | AutoDrive.asi | 自动驾驶：汽车 / 船 / 直升机 / 飞机，沿地图航点行驶；Fast / Smart 两种风格；带面板 |
| `Aimbot/` | Aimbot.asi | 独立自瞄：锁头 / 胸 / 腿，目标选择选项（仅视觉内、只锁人、只锁警察、跳过车内等），带面板 |

## AutoDrive

提取自 Kerosene（MIT License）的 autodrive 并独立重写。

- 地图上手动设航点，坐进载具按 `F1` 开始 / 停止
- `F2` 打开面板：面板里调开关、风格（Fast / Smart）、速度（60–200 km/h）
- 手柄：`LB + 十字键下` 开关、`LB + 十字键上` 面板
- Smart 风格：直接开向航点，检测前车、变道超车（超车时允许压路肩 256）、跟车减速、跑过会掉头
- 支持船（`TASK_BOAT_MISSION`）、直升机（`TASK_HELI_MISSION`，到点附近自动降落）、飞机（`TASK_PLANE_MISSION`）
- 设置保存在 `mods/AutoDrive.ini`，日志 `mods/AutoDrive.log`

## Aimbot

- 默认开启，只在按住瞄准时生效，不自动开火
- `F3` 打开面板：方向键上下选、左右改，`Enter` 切换
- 面板项：Aimbot、Part（Head / Chest / Leg）、FOV、Smooth、Aim Snap、Visible Only、People Only、Skip Vehicles、Police Only、Fighting You、Only While Aiming
- 手柄：`RB + 十字键上` 面板；面板内十字键 + `A`；瞄准时右摇杆左右拨动换目标
- 设置保存在 `mods/Aimbot.ini`，日志 `mods/Aimbot.log`

## 编译

需要：

- Visual Studio BuildTools（MSVC，`cl` 支持 C++20）
- ViceHook 0.10.0 SDK（`SDK/inc` 与 `SDK/lib/ViceHook.lib`）

设置环境变量 `VH_SDK` 指向 ViceHook SDK 目录（不设则默认 `..\..\vicehook-0.10.0\SDK`），进入对应目录运行 `build.bat`：

```bat
set VH_SDK=D:\path\to\vicehook-0.10.0\SDK
cd AutoDrive
build.bat
```

产物 `AutoDrive.asi` / `Aimbot.asi` 放进 `vodka-0.6.3/mods/` 即可，参数保存在同目录的 `.ini` 里。

## 许可

- AutoDrive 源自 Kerosene（https://github.com/ACDevkit/Kerosene ，MIT License）
- Aimbot 为独立实现
