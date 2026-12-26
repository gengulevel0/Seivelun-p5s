# Seivelun Framework (`Seivelun-p5s`) v1.5.0

面向 **《女神异闻录5 乱战：魅影攻手》（Persona 5 Strikers / Steam v1.03 x64）** 的模块化 C++20 图形、性能与原生插件框架。

> **⚠️ 从 `v1.4.0` 及更早版本升级必看**：`v1.4.1+` 已将主入口 DLL 从 `dinput8.dll` 切换为 `xinput1_3.dll`，升级前请务必**先删除游戏根目录下的旧版 `dinput8.dll`**，再解压新版文件！（框架已内置旧版残留检测与进程互斥保护，误留时会自动弹窗提醒并防止崩溃。）

- **作者**：更古Level0
- **Bilibili**：https://space.bilibili.com/409561082
- **YouTube**：https://www.youtube.com/@level0562
- **问题反馈邮箱**：`satenruiko3100@gmail.com`

---

## 核心模块分支

### 1. 帧率与性能 (`Framerate & Pacing`)
- **无倍速定频高帧率引擎**（*`v1.4.1` 彻底根治 120 / 180 / 240 FPS 高帧率下人格面具技能与多特效叠加时的动画减速问题*）：
  - **推荐零丢特效档位**：`60 / 90 / 120 / 180 / 240 FPS`
  - **【实验】非 30 倍数刷新率档位**：`72 / 144 / 150 / 165 FPS`（采用精确整除步长 `396000`）
- **双线程 PLL 相位锁定直线锁帧器**（*`v1.5.0` 升级主从 PLL 时钟同步、MMCSS `Games` 高优先级调度、`MaximumFrameLatency=2` 与零分配监测条热路径*）：模拟线程与渲染线程相位锁定于微秒级 QPC 晶振周期，输出极致平滑直线帧时间与稳定 `1% Low`。
- **⚠️ 重要提示**：**请勿同时开启 RTSS、NVIDIA 控制面板或 AMD Adrenalin 的外置锁帧功能！**

### 2. 超分与画质 (`Upscaling & Quality`)
- **AMD FSR 4.1.2（DX11 ↔ DX12 异步互操作）**
- **NVIDIA DLSS 4（原生 DX11 NGX，自动按显卡架构选用高速 CNN E / Transformer K，并自动隔离 NVIDIA App 全局覆盖）**
- **Intel XeSS 2 【实验】（DX11 ↔ DX12 异步互操作，支持 AMD / NVIDIA / Intel 全平台 GPU）**
- **合并画质与渲染比例免重启热切换**：覆盖 `0.5x 性能` ~ `1.0x 原生AA (DLAA)` 及 `1.5x / 2.0x 超采样 + NativeAA (DLAA)`，并保持菜单 3D 模型原生分辨率清晰度 (`FullResMenu3D`)。

### 3. 显示与超宽屏适配 (`Display & Ultrawide`)
- **自定义 / 超宽屏分辨率覆写**：自动识别桌面分辨率或自由指定宽高（内置 `2560x1080` / `3440x1440` / `3840x1600` / `5120x1440` / `2560x1600` 预设）。
- **实时 Hor+ 3D 宽高比与视野修复**：自动修正 `21:9` / `32:9` / `16:10` 下的 3D 比例，附带 `-10° ~ +30°` 额外 FOV 滑条。
- **实时 2D UI 防拉伸修复**：在非 16:9 屏幕上自动将 2D UI 视口与裁剪区域居中锁定为 16:9。
- **引擎级 4K 动态 UI 文字渲染**（*`v1.5.0` 新增，默认开启、支持实时热切换*）：将 `ScreenLayout` 离屏文字缓存提升至 `2×` 分辨率渲染，彻底解决 4K 下技能名、说明与对话字体模糊问题。

### 4. 战斗 UI 自定义隐藏 (`Battle HUD`)
- **14 项独立细粒度开关 + `F11` 一键总开关**：可自由勾选任意组合——人物头像与 HP/SP、换人 / Baton Touch 提示、右侧小地图、右上任务目标与距离、右下当前位置/区域名、右下按键提示与操作引导、敌人/Boss 血条与状态槽、伤害数字与受击特效、锁定框/准星/子弹槽、魅影移动与机关标点、警戒度/双叶播报/拾取弹窗、左上角日期、人格面具/技能面板、总攻击/Showtime 演出覆盖层。
- 暂停菜单、人格面具/装备/系统菜单、标题界面、教程与剧情对话始终保持正常显示。

### 5. MOD 管理与前置加载器 (`Mod Loader & Add-ons`) — *v1.4.0 升级 SDK C ABI v2 与 SEH 崩溃隔离*
将 Seivelun 作为 P5S MOD 的统一前置框架，无需修改游戏原始 `.rdb` / `.rdb.bin` 归档：
- **原生 C/C++ 插件 SDK v2（[`sdk/seivelun_plugin_api.h`](sdk/seivelun_plugin_api.h) | [`sdk/README.md`](sdk/README.md)）**：
  - **宿主 SEH 崩溃隔离与自动熔断**：插件初始化与所有运行期回调均包裹在 Windows SEH 沙箱中；单个插件发生非法内存访问或未捕获异常时自动熔断并标注 `[Faulted: 0x... @ site]`，绝不拖垮游戏进程。
  - **兼容校验声明**：`mod.json` 支持 `"game"`（如 `"p5s"` / `"any"`）与 `"minSeivelunVersion"` 校验，不兼容 MOD 自动拦截并提示原因。
  - **跨插件服务总线 & 通用基础能力**：新增 `PatternScan`（IDA 特征码扫描）、`RegisterFrameObserver`（每帧 Present 回调）、`GetD3D11Device` / `GetD3D11Context` / `GetGameHwnd` 以及 `RegisterService` / `GetService` 跨插件服务总线，便于插件间安全解耦协作。
  - 共享 ImGui 上下文/中文字库、MinHook、安全内存读写与游戏 UI 提交观察者，插件界面直接收纳于「MOD 管理与前置加载器」对应条目下。
- **D3D11 运行时无损高清纹理替换 (`Seivelun\mods\<Mod名>\textures\`)**：支持 `.dds`（BC7/BC3/BC1/RGBA8 多级 Mipmap）与 `.png`，按原始纹理 Mip0 内容哈希匹配并自动适配 sRGB / UNORM / TYPELESS 视图；*`v1.5.0` 升级 COM `SetPrivateData` 生命周期绑定*，彻底消除大容量 4K UI 贴图包下的丢特效问题，保持游戏逻辑 UV 尺寸不变（UI 绝不缩小错位），并在超分面板清晰显示 `GB / MB` 显存信息。
- **通用光荣 RDB 松散文件覆盖 (`Seivelun\mods\<Mod名>\rdb\`)**：通过 Hook 游戏内置 RDB 资源加载器与 `CreateFileW`，支持直接放入 `0xXXXXXXXX.file` 或原始 `.g1n`（字体）/ `.g1t` / `.g1m`（自动封装 `IDRK0000` 缓存），可托管任意未来 P5S 资源 MOD。
- **配套 / 测试 MOD**：
  - `P5S-4K-UI-Fonts`：4K 全 UI 与艺术字体贴图重制包（1,961 张去重 BC7 DDS）。
  - `P5S-Persona-Editor`：**为测试 MOD 加载器与原生插件系统而编写的测试 MOD**（人格面具修改器，打开面具/队友状态/天鹅绒房间面板自动识别，支持等级、五维与分类筛选技能实时修改）。

### 6. 框架设置、主题与多语言 (`Settings`)
- **4 套界面配色主题**：内置 4 套不同风格的明暗配色主题，支持游戏内免重启切换。
- **系统语言自动识别（8 国语言）**：支持 **简体中文 / English / 日本語 / 한국어 / Français / Italiano / Deutsch / Español**，首次启动自动跟随 Windows 系统语言，支持游戏内免重启无缝切换。
- **独立缩放 & 可自定义左上监测条**：分别独立调节主框架窗口大小与左上角帧数监测条大小；`Home` 键一键开关左上监测条，并可自由勾选显示内容（版本号、帧数、`1% Low`、帧时间、超分类型与档位、原始/输出分辨率）。
- **开启菜单自动锁定游戏鼠标**：呼出框架菜单期间自动拦截游戏鼠标移动、视角旋转与误触点击（覆盖 Win32 / RawInput / DirectInput8）。

---

## 极简安装指南（仅 1 个 DLL + 1 个文件夹）

将压缩包解压至 Steam P5S 游戏根目录（与 `game.exe` 同级）。发布包包含 `xinput1_3.dll`、`Seivelun\` 文件夹与 `README.md`（已移除会与游戏原版 `license\` 目录重名冲突的 `LICENSE` 文件，且避让常见 `dinput8.dll` MOD）：

```text
<P5S 游戏根目录>\
├── xinput1_3.dll                      ← Seivelun 主框架（避让 dinput8.dll，无需 ASI Loader）
└── Seivelun\                          ← 运行时依赖与自动生成的配置/日志目录
    ├── amd_fidelityfx_loader_dx12.dll ← FSR 4（按需保留）
    ├── amd_fidelityfx_upscaler_dx12.dll
    ├── nvngx_dlss.dll                 ← DLSS 4（按需保留）
    ├── libxess.dll                    ← XeSS 2（按需保留）
    ├── mods\                          ← 放置第三方 / 4K UI / 原生插件等 Seivelun 前置 MOD
    │   ├── P5S-4K-UI-Fonts\
    │   │   ├── mod.json
    │   │   └── textures\*.dds
    │   └── P5S-Persona-Editor\
    │       ├── mod.json
    │       └── P5S-Persona-Editor.dll
    ├── Seivelun.ini                   ← 首次启动自动生成
    └── Seivelun.log                   ← 首次启动自动生成
```

### 升级说明与其他 MOD 共存

- **常规版本更新（`v1.4.1+` 升级）**：已安装 `v1.4.1` 或更新版本的用户，后续升级框架**只需覆盖更新游戏根目录下的 `xinput1_3.dll` 单个文件即可**，无需重新拷贝 `Seivelun\` 目录下体积较大的超分运行库（DLSS / FSR / XeSS），已安装的 MOD 与配置文件也会完整保留。
- **从 `v1.4.0` 及更早版本（`dinput8.dll`）升级必读**：若此前安装过旧版 Seivelun，请先**删除游戏根目录下的旧版 `dinput8.dll`**，再解压新版 `xinput1_3.dll`（框架已内置旧版残留检测与进程互斥保护，误留时会自动弹窗提醒并阻止双开崩溃）。
- **与 `dinput8.dll` 类第三方 MOD 共存**：Seivelun 已切换至 `xinput1_3.dll` 代理入口，与使用 `dinput8.dll` 的第三方 MOD / ASI Loader 不存在文件名覆盖冲突（注意：若其他 MOD 同样深度接管 DXGI / D3D11 渲染管线或超分界面，例如 ReShade / 其他超分插件，仍可能因渲染层 Hook 竞争产生冲突）。
- **与其他 `xinput1_3.dll` 手柄类插件共存**：如需同时使用自定义 `xinput1_3.dll`（如 x360ce），将其重命名为 `xinput1_3_chain.dll` 放在游戏根目录或 `Seivelun\` 下即可自动链式加载。

---

## 默认快捷键

- **`Insert`**：展开 / 隐藏 Seivelun 框架菜单（开启时自动锁定游戏鼠标）
- **`Home`**：开启 / 关闭左上角帧数监测条
- **`F8`**：快速切换 原生 `60 FPS` / 目标高帧率
- **`F9`**：循环切换常用帧率档位（`60 / 90 / 120 / 180 / 240 FPS`）
- **`F11`**：一键开启 / 关闭自定义战斗 UI 隐藏
- **`F10`**：抓取 1 帧 D3D11 管线诊断日志

---

## 从源码编译（Build from Source）

### 环境要求
- Windows 10/11 x64
- Visual Studio 2022（或 VS 2022 Build Tools，勾选「使用 C++ 的桌面开发」）
- CMake 3.25+ & Ninja（VS 2022 自带）

### 第三方 SDK 准备
- **MinHook** 与 **Dear ImGui (`v1.91.8`)** 会在配置时通过 CMake `FetchContent` 自动拉取（若本地已有 `third_party/minhook` 与 `third_party/imgui` 则自动优先使用）。
- 因体积与厂商许可原因，本仓库不包含闭源超分 SDK 二进制文件。请从官方仓库下载并按如下目录放置到 `third_party/`：
  - `third_party/ffx-sdk/` — [AMD FidelityFX SDK v2.4.0](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK)
  - `third_party/dlss/` — [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS)
  - `third_party/xess/` — [Intel XeSS SDK](https://github.com/intel/xess)

### 一键编译
```powershell
.\scripts\build.ps1 -Config Release
# 需要彻底清理重建时：
.\scripts\build.ps1 -Config Release -Clean
```

编译产物位于 `build\ninja-release\`：`xinput1_3.dll`、`Seivelun.asi` 与 `P5S-Persona-Editor.dll`。

---

## 致谢与许可

- 本项目源码基于 **MIT License** 开源，详见 [LICENSE](LICENSE)。
- 第三方组件与 SDK 归属详见 [THIRD_PARTY_LICENSES.txt](THIRD_PARTY_LICENSES.txt)（MinHook、Dear ImGui、P5SHighFps、AMD FidelityFX SDK 2.4.0、NVIDIA DLSS SDK、Intel XeSS SDK）。
