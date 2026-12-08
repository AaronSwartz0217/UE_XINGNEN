# NibsPerf 工具说明与移除指南

本文说明 NibsPerf 是什么、怎么用，以及如何在不影响项目的情况下禁用它或彻底移除。
功能细节、指标阈值和 CSV 字段见插件根目录的 `README.md`。

## 一、这个工具是做什么的

NibsPerf 是 NIBS 项目（UE 5.4 / Quest 3）的运行时性能面板与 CSV 留档插件，主要用于真机性能验收和问题定位。

- **运行时性能面板**：手柄唤起后，在 VR 世界中显示 FPS、Frame P50/P95/P99、CPU/GPU、DrawCall、提交三角形、纹理显存、粒子数、半透明占比等指标，并按 PASS / WARN / FAIL / VETO 着色。
- **配置检查**：按 `ConfigCheckItems` 白名单检查关键 CVar（如 MSAA、MobileHDR、AO、DBuffer、Foveation），不匹配会计入 `config_mismatch`。
- **CSV 留档**：按会话输出 `_summary.csv`、`_frames.csv`、`_events.csv`，便于和 T-03 纹理审计结果按 `level` 对齐。
- **编辑器侧纹理流送审计面板**：位于 `Source/NibsPerf/Private/Editor`，只在编辑器构建中编译，不会进入打包版本。

默认行为：面板不显示、不采样、不写 CSV，只在每帧做一次手柄按键轮询，运行开销可以忽略；唤起面板后才开始记录。

唤起方式：左手柄 **X 短按** 显示 / 隐藏面板；面板上的 REC 按钮或右手 **A** 控制记录；数字键 1/2/3 或左摇杆左右切页。

## 二、怎么启用

1. 插件目录放在 `Plugins/NibsPerf`。
2. 在 `Seamless.uproject` 中确认已启用：

   ```json
   { "Name": "NibsPerf", "Enabled": true }
   ```

3. 右键 `.uproject` → Generate Visual Studio project files，重新编译。
4. 配置项在 `Project Settings > Plugins > Nibs Perf`，对应 `DefaultGame.ini` 的 `[/Script/NibsPerf.NibsPerfSettings]`。

## 三、怎么禁用（保留文件，推荐先这样做）

1. 关闭 UE 编辑器，确认没有正在进行的打包或 Cook 进程。
2. 编辑 `Seamless.uproject`，把 NibsPerf 条目改为 `"Enabled": false`，或直接删除该条目。
3. 重新生成工程文件并编译；之后打出的包不再包含 NibsPerf。
4. `DefaultGame.ini` 中的 NibsPerf 配置段可以保留，插件禁用后不会生效；确认不需要后再删除。

适用场景：只想让某个版本不出现性能面板，但以后还要继续使用。

## 四、怎么彻底移除

1. 关闭编辑器、打包进程和 UnrealPak 等相关进程。
2. 从 `Seamless.uproject` 中删除 NibsPerf 条目。
3. 备份后删除整个 `Plugins/NibsPerf` 目录。
4. 重新生成工程文件并编译。
5. 重新打包，确认包内不再包含 `NibsPerf` 相关模块和资源。

注意：

- 如果蓝图、C++ 或配置里引用了 NibsPerf 的类型、接口或控制台命令（`nibs.Perf.*`），必须先清理这些引用，否则会出现编译失败或加载报错。
- 设备上已经生成的 CSV 位于 `/sdcard/Android/data/<包名>/files/NibsPerf/`，删除插件不会自动清理，需要手动删除。
- 移除后 `Saved/`、`Intermediate/` 中的旧产物可以保留，重新编译会自动覆盖或忽略。

## 五、相关文档

- `README.md`：完整功能、指标阈值、配置项、CSV 字段与已知限制。
- `Docs/Overview_and_Removal.md`：本文件，工具作用与移除步骤。
