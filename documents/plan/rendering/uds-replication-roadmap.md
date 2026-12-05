# UDS 复刻路线图

## 状态

- 类型：未来功能路线与执行计划
- 状态：初版范围评估，尚未进入实现阶段
- 更新时间：2026-08-07
- 目标对象：在 VulkanLearn 中复刻 UE Ultra Dynamic Sky / Ultra Dynamic Weather 的核心运行时体验
- 推荐目标：先完成 UDS + UDW 的视觉核心，不追求 Blueprint、编辑器和资产格式的一比一兼容

## 1. 目标与边界

### 1.1 复刻目标

目标不是移植 UE 的代码或资源，而是在 VulkanLearn 中建立等价的运行时能力：

- 可连续运行的 time-of-day 和太阳/月亮系统
- 稳定、可调的程序化天空和物理大气表现
- 2D 云层到体积云的可升级路线
- 雾、aerial perspective 和云遮挡
- clear、cloudy、foggy、rainy、storm 等天气状态及平滑过渡
- 降水、风、湿润材质、积水和基础地表反馈
- 低频或分帧收敛的 SH、环境 cubemap 和 prefilter IBL
- JSON 配置、运行时调试和质量档位

### 1.2 不在第一阶段复制的内容

- UE Actor、Component、Blueprint、Editor Details 面板和 Sequencer API
- UE/Niagara 资产格式以及 UDS 的付费代码、材质、纹理、声音和特效资源
- 多人同步、网络天气、开放世界分区和无缝旅行
- 复杂室内天气排除、局部天气体积和完整季节系统
- 完整的天空音频、雷声素材和后期镜头特效资产

这些能力可以在视觉核心稳定后作为独立扩展，不应混入第一条实现链路。

### 1.3 目标分档

| 档位 | 内容 | 估算 |
| --- | --- | ---: |
| 演示级 UDS Lite | 艺术化动态天空、昼夜、2D 云、简单高度雾、天气预设、基础雨、湿润和闪电 | 10–14 人周 |
| UDS 天空核心 | 物理大气、aerial perspective、单层体积云、云阴影、时域更新、动态 IBL | 24–34 人周 |
| 推荐目标：UDS + UDW 视觉核心 | 天空核心 + 天气状态、降水、风、湿润、积水、涟漪、雷暴和调试工具 | 38–55 人周 |
| 高完成度功能对标 | 多层云、局部天气、室内排除、积雪、尘土碎片、季节、存档、多人同步和工具链 | 80–120 人周 |

以上估算按一名熟悉本项目和 Vulkan 的高级图形程序员计算，包含基础集成、调试和性能验证，但不包含高质量内容资产制作。实际排期建议额外预留 25%–35% 缓冲。

## 2. 当前基线

### 2.1 已有能力

- `SkyParametersGPU` 已包含太阳、颜色渐变、地面颜色和太阳光晕参数
- 场景 JSON 已支持 `proceduralSky` 环境类型和程序化天空参数
- `skyToCubemap` 已能在 GPU 上把程序化天空写入 cubemap
- 已有 environment cubemap、SH 漫反射 IBL、prefiltered specular IBL 和 BRDF LUT
- Sky Pass 已使用 fullscreen triangle 和视线重建
- GBuffer 已有 `sceneDepth` 与 `gbufferVelocity`，可作为后续时域云雾的输入基础
- 当前工作区已有 SpeedTree 风状态和运行时风力控制入口
- Render Graph、材质反射、运行时控制台和 Tracy/NVTX 标记可以复用

### 2.2 主要缺口

- 当前天空模型是艺术化渐变加太阳盘，不是物理大气模型
- `cloudControls` 目前只是 GPU 数据预留，没有云层、云影或体积云 pass
- 当前没有独立的天气状态、天气预设和参数过渡系统
- 当前没有通用的 3D 噪声纹理或体积纹理资源链路
- 当前有运动矢量，但没有完整的 TAA、历史颜色、时域重投影和历史资源管理
- 当前没有通用 GPU 降水粒子系统
- 当前没有全局材质天气参数集合，wetness、puddle、snow 等不能统一驱动 PBR 材质
- 环境 IBL Phase 0 已完成 dirty、分帧预算、active/pending 提交和 GPU timestamp；后续天气系统直接复用该调度基础
- 当前没有面向天气调参的专用 UI，只能依赖 JSON、控制台和调试视图

### 2.3 必须优先处理的性能问题

旧程序化环境路径曾在单帧内全量录制 cubemap、SH 和 prefilter。Phase 0 已将该路径改为按代际和预算分帧更新，当前契约见 `documents/contracts/environment-update-scheduler.md`。

在接入 time-of-day 之前必须完成：

1. 背景天空和 IBL 派生资源解耦
2. Sky、SH、cubemap、prefilter 各自维护 dirty 状态
3. cubemap face、prefilter mip 和 SH 支持独立更新预算
4. 新环境资源完成前继续使用旧资源
5. 记录每个派生资源的完成进度和 GPU 时间

### 2.4 UDS 研究基准场景

第一阶段使用 `scenes/SC_uds_mountain_range.json` 作为大尺度户外背景板。

- 源资产：Gaea `mountain_range_01`
- 网格：513×513 顶点网格，524,288 个三角面
- 运行时尺度：500 米见方，约 87 米高差
- 纹理：4096×4096 Base Color、Normal、Roughness、AO 与原始 Height
- 用途：验证 Sky、IBL、Time of Day、height fog、aerial perspective、云影和天气能见度
- 约束：保留完整网格和原始纹理，不通过减面、裁剪或移除远景降低测试压力

该场景是环境系统集成基准，不替代后续用于材质 wetness、puddle 和
snow accumulation 的近景 PBR 校准场景。

资源验收状态（2026-08-09）：

- [x] 场景、模型、材质和纹理 JSON 通过运行时校验
- [x] Base Color 使用 sRGB；Normal 与 packed PBR 使用 linear
- [x] packed PBR 通道为 `R=roughness`、`G=metallic(0)`、`B=AO`
- [x] normal map R/G 方向与高度图梯度及当前 MikkTSpace 约定一致
- [x] 山地 OBJ 通过模型级 `importOptions.generateSmoothNormals=true` 生成缺失的平滑法线；Assimp 不再全局生成法线
- [x] OBJ、JPEG 和 PNG 资源由 Git LFS 管理
- [x] 派生 packed PBR 贴图可通过工具脚本确定性重建
- [x] 三次 World reload stress 和 300 帧 frame smoke 通过

## 3. 目标架构

### 3.1 数据流

```text
Scene JSON / Runtime Commands
            ↓
TimeOfDayController + WeatherController
            ↓
      WeatherState / SkyState
            ↓
        WorldSnapshot
            ↓
     SkyStateGPU / WeatherStateGPU
            ↓
Atmosphere LUT / Sky / Clouds / Fog / Precipitation
            ↓
      Environment Update Scheduler
            ↓
  environmentCube / SH / prefilter
            ↓
       PBR and post-process
```

### 3.2 责任划分

| 模块 | 职责 |
| --- | --- |
| `TimeOfDayController` | 游戏时间、日期、太阳/月亮方向、昼夜曲线和天体状态 |
| `WeatherController` | WeatherPreset、WeatherState、状态过渡、风、湿度、云量、能见度和降水强度 |
| `SkyAtmosphereRenderer` | transmittance、multi-scattering、sky-view LUT 和天空颜色 |
| `CloudRenderer` | 云密度、ray marching、云层合成、云影和时域重投影 |
| `FogRenderer` | height fog、distance fog、aerial perspective 和场景深度合成 |
| `PrecipitationSystem` | 雨雪粒子、风偏移、相机范围、遮挡和质量档位 |
| `SurfaceWeatherBridge` | 将湿润、积水、积雪和涟漪状态提供给材质/PBR |
| `EnvironmentUpdateScheduler` | environment cubemap、SH、prefilter 的 dirty、预算、分帧和资源切换 |
| `WeatherDebugView` | 参数查看、状态过渡、派生资源进度和性能信息 |

### 3.3 数据布局原则

- 长期天气和天空状态使用独立的 `SkyStateGPU`、`WeatherStateGPU`，不继续扩张 `UBOGlobal`
- CPU 只做状态计算、参数上传、dirty 标记和任务调度
- CPU 不采样天空、不执行 SH 投影、不生成 cubemap、不生成 prefilter
- lighting shader 不判断天气类型，只读取已经准备好的环境资源和天气结果
- Sky Pass、Cloud Pass、Fog Pass 使用明确的输入输出资源，不依赖隐式全局状态
- 所有天气效果必须有质量档位和可关闭路径

## 4. 分阶段执行计划

### 2026-12-04 执行顺序补记

UDS 在独立的 `codex/uds` 与 `codex/uds-assets` 上推进。保留下面的完整范围和历史估算；
实际先做 Phase 1 的最小太阳驱动和 Phase 2 的晴空闭环，不等完整昼夜控制器，也不把雾或云放进首版。

| 顺序 | 交付 | 放行条件 |
| --- | --- | --- |
| 1. 单次散射基准 | 固定地球参数，离线计算透射率及 Rayleigh/Mie 单次散射 | 解析垂直光柱、地球遮挡、RGB 趋势、积分收敛检查通过 |
| 2. GPU 晴空 | 新增 `skyAtmosphere` 环境源，按 Hillaire 路线做 Transmittance、Multi-Scattering、Sky View LUT；保留 HDRI 与旧程序化天空 | 固定曝光比较正午、低太阳、黄昏；先关闭多重散射，用同输入的线性 HDR 数值对比离线基准 |
| 3. 光照闭环 | 一个太阳方向驱动天空、直射方向光和 CSM；直射使用地面透射率；复用 cubemap → SH/prefilter | 灰球和镜面球同框验证；背景太阳盘不重复烘进 IBL，保留散射光晕；IBL 固定采样高度并按冻结代际发布，相机移动不触发重烘 |
| 4. 空中透视 | 按场景深度合成 `场景颜色 × 透射率 + 路径内散射` | 近远景对照，明确与现有 `environment.fog` 的叠加规则，不重复计算同一介质 |
| 5. 昼夜、云和天气 | 补齐 Phase 1 剩余能力，再按 Phase 3 及后续阶段推进 | 晴空光照先验收；云遮蔽和天气过渡分别验证 |

**云系统范围决定：不做 2D 云，也不把它作为低画质回退。** 下文 Phase 3A、
UDS Lite 和 M1 中涉及 2D 云的条目仅保留作历史记录，不再作为执行或验收条件。
夜景收尾后直接进入单层、低分辨率体积云原型，覆盖率贴图和风场直接驱动云体。
先在山脉场景验收云体厚度、移动视差和日月受光；时域重投影、地面云影和天气过渡后置。

**首个检查点（离线，已验证）。** 运行
`py -3 tool/validation/verify_atmosphere_single_scattering.py`。
基准采用球形大气、指数密度、Rayleigh 相函数和 Henyey–Greenstein 气溶胶相函数；
距离用 km，消光系数用 km⁻¹，RGB 输出按单位入射太阳辐照度归一，不用于直接标定引擎 lux。
太阳为平行光，地表仅遮挡，不含臭氧、地面反照、多重散射、太阳盘或曝光。
正午天顶、低太阳近地平线、黄昏天顶三组样本，内外积分各从 512 加密至 1024 步，
最大单通道相对变化为 **0.072%**。这是积分收敛证据，不是 GPU 精度或真实天空颜色的声明；
下一阶段做数值对比时需先对齐相函数、系数及边界条件。

**第二个检查点（GPU 直接积分，已验证）。** 使用 MinGW `g++`、Vulkan SDK 和 Vulkan 1.2
计算设备，运行 `py -3 -B tool/validation/verify_atmosphere_gpu.py`。脚本用 `glslc` 编译 probe，
用 `spirv-val` 校验，再通过无窗口 Vulkan compute 回读未曝光的透射率和单次散射 RGB。
在 RTX 3080 上启用 Vulkan validation layer 跑通 10 组固定射线，包含正午、低太阳、
黄昏、深夜、地表交点和高空擦边。GPU 512 步对 CPU 512 步最大相对差为 **0.0003%**，
对 CPU 1024 步为 **0.0720%**（统计参考值不小于 `1e-5` 的通道）。
门槛分别为 0.1% 和 1%，弱信号使用 `1e-8` 的绝对误差下限，参考为零时要求精确为零。
这一检查点只验证散射公式及 GPU 数值，尚未增加场景环境类型、LUT 资源或正式渲染路径。

**第三个检查点（Transmittance LUT 原型，已验证）。** 运行
`py -3 -B tool/validation/verify_atmosphere_lut.py`。GPU 以 512 步积分生成 `256×64` FP32 表；
横轴是归一化的到大气顶路径长度，纵轴是归一化的地平切线长度。表只包含未被地表挡住的射线，
采样前单独判定地表遮挡，避免双线性过滤跨越遮挡边界。
在 RTX 3080 上启用 Vulkan 校验层，回读 GPU 生成的表并在 CPU 侧双线性重建，
对照 2048 步双精度积分的 364 条射线（含近地、高空和地平切线两侧）。
遮挡样本均为零，最大通道绝对误差为 **0.000417**，参考值不小于 `0.01` 的通道最大相对误差为
**1.041%**。本检查点使用 SSBO 回读，未验证 Vulkan 纹理格式、硬件过滤或正式环境资源生命周期。

**第四个检查点（Transmittance LUT 纹理路径，已验证）。** 同一脚本现在对照 FP32 缓冲表，
并让 GPU 写入 `256×64 RGBA16F` 图像。图像从 `GENERAL` 转为 `SHADER_READ_ONLY_OPTIMAL` 后，
用 clamp-to-edge 线性采样器和着色器内的地表遮挡判定查询同一批射线。
在 RTX 3080 上启用 Vulkan 校验层与同步校验，364 条全部通过，150 条遮挡射线精确为零。
相对 2048 步 CPU 积分，最大绝对误差为 **0.000709327**，参考值不小于 `0.01` 的通道最大
相对误差为 **0.928%**；相对 FP32 表的 CPU 双线性重建，最大绝对差为 **0.00061348**。
此处仍为无窗口探针，未接正式环境资源。Sky View 的单次散射路径可以复用该采样函数。

**第五个检查点（单次散射 Sky View LUT，已验证）。** 运行
`py -3 -B tool/validation/verify_atmosphere_sky_view.py`。GPU 为指定观察高度和太阳仰角
生成 `192×128 RGBA16F` 表，沿视线做 256 步积分，每步从透射率纹理采样太阳光透射率。
方位角相对太阳并折叠到 `[0, π]`；仰角分成通往大气顶和撞地两块，各自加密地平线，
线性过滤不跨越两块。撞地只截断积分，不加地表反照；没有太阳盘、曝光或多重散射。
RTX 3080 上开启 Vulkan 校验层与同步校验，7 组观察高度和太阳仰角共 84 条射线通过，
22 条零值射线精确为零，镜像方位采样一致。与 768 步 CPU 积分相比，最大绝对误差为
**0.000361957**，参考值不小于 `0.001` 的通道最大相对误差为 **1.376%**。
探针覆盖两张表的生成、屏障和硬件采样；尚未接入运行时天空或验证逐帧重建预算。

**第六个检查点（可选运行时背景，已验证）。** `skyAtmosphere` 在 World 准备阶段烘焙固定太阳角度的
海平面 Sky View，只替换可见背景。资源分支的 `SC_uds_atmosphere_noon`、
`SC_uds_atmosphere_low_sun` 和 `SC_uds_atmosphere_twilight` 用同一固定曝光验收，
原 `SC_uds_mountain_range` 保持程序化天空。启动日志的 `SkyAtmosphere LUT submit/wait ms`
包含命令录制、提交和 CPU 等待；支持时间戳时同一行另报两次 LUT dispatch 各自的 GPU 时间。
这里测量的是场景加载重建，不代表逐帧重建预算。
使用 `py -3 -B tool/validation/verify_atmosphere_runtime.py --exe build-uds/bin/main_game.exe --output artifacts/uds-runtime-02`
在 RTX 3080 上以双线程、常规 Vulkan 校验运行四个场景，每个 45 帧，全部出图并正常退出。
三个物理天空各生成一次 LUT；透射率 GPU 时间约 **0.185 ms**，Sky View 为 **0.685–0.760 ms**，
提交和 CPU 等待合计 **2.064–2.137 ms**。原程序化天空没有触发大气 LUT。
独立探针的 LUT 同步校验通过；实景开启全帧同步校验时，新天空和原程序化天空都报告相同的
`vkCmdUpdateBuffer` 写后写告警，未在本检查点修复。

**第七个检查点（多重散射开关）。** `environment.atmosphere.multiScattering=true` 在透射率后、
Sky View 前生成高度 × 太阳天顶余弦表。近似基于 Hillaire 的各向同性闭合：球面平均的一次
散射作为源项，散射率积分的球面平均作为反馈，累加为几何级数。不考虑地面反照或臭氧。
运行 `py -3 -B tool/validation/verify_atmosphere_sky_view.py` 对照未曝光的 GPU 浮点读数；
给实景验收脚本加 `--compare-multiple`，可从相同作者场景派生开关两版并记录截图与时间戳。
这一验收验证新增项的非负性、可测贡献和黑地表边界，不等同于与独立高阶辐射传输解逐点对照。
RTX 3080 上，三组对照与原程序化天空均通过常规 Vulkan 校验；无窗口 GPU 探针通过同步校验。
三组未曝光样本的最大线性通道增量依次为 `0.021515`、`0.006287`、`0.001137`。
多重散射 dispatch 为 **8.87–10.72 ms**，只在场景加载构建，不进入逐帧路径。

**第八个检查点（太阳直射与天空 IBL，已验证）。** `environment.atmosphere.lighting=true`
让背景与 IBL 使用同一张 Sky View；现有 SH 和预过滤按分帧预算发布。主方向光和 CSM 使用
同一太阳方向，海平面透射率只调制方向光颜色。`SC_uds_atmosphere_lighting` 用灰球、镜面球和
地面验收。运行 `py -3 -B tool/validation/verify_atmosphere_runtime.py --exe build-uds/bin/main_game.exe --output artifacts/uds-lighting-02 --lighting`：
RTX 3080 上双线程与常规 Vulkan 校验下五组均出图并正常退出。仅直射能照亮灰球，
仅 IBL 能照亮两球；太阳仰角 −3° 时两球采样像素与同场景零照度版本一致。
太阳盘、动态重建及空中透视不在本检查点内。

**第九个检查点（空中透视，已验证）。** `environment.atmosphere.aerialPerspective=true`
用不透明深度和 RGB 透射率合成单次散射，之后由原有体积雾独立合成。
`SC_uds_aerial_perspective` 复用山脉资产，在约 5 km 宽的场景中用固定曝光比较关闭、开启、
以及叠加局部雾三种配置。运行
`py -3 -B tool/validation/verify_atmosphere_runtime.py --exe build-uds/bin/main_game.exe --output artifacts/uds-aerial-02 --aerial`。
双线程与常规 Vulkan 校验下三组均出图并正常退出。5 个无遮挡天空点不变；28 个山体采样点
中，空中透视最大 8-bit 通道变化为 8，叠加局部雾的最大额外变化为 84。

**高度雾 UE 5.4 对照。** 本机 UE 5.4.4 的 `HeightFogCommon.ush` 从
`DistantSkyLightLutTexture` 取独立于视线的环境散射色；`SkyAtmosphere.usf` 在固定高度对
球面方向求平均，默认 6 km。VulkanLearn 采用同样的数据流，去掉镜像天空补底；仅环境雾时
解析积分指数密度，未复刻 UE 的方向性散射项。相同山脉、相机和曝光下，常规 Vulkan 校验
运行通过，但平均天空光偏蓝、地平线附近的天空偏暖，交界仍可见。这是本场景的实测差异，
不是像素级 UE 对齐证据。

**昼夜首个检查点（固定时刻，已验证）。** `SC_uds_time_of_day` 在北纬 35° 的春分模型下
由 `timeOfDayHours` 推导太阳方向。运行
`py -3 -B tool/validation/verify_atmosphere_runtime.py --exe build-uds/bin/main_game.exe --output artifacts/uds-time-of-day-01 --time-of-day`，
以相同相机、固定曝光对照 06:30、12:00、17:30 和 00:00。双线程实机验证通过：
早晚照明分布不同，白天有可见照明，午夜采样无可见太阳光。这里仍是场景加载时烘焙；
连续时钟、暂停跳时和运行时 LUT 更新不属于这项验收。

**昼夜第二个检查点（运行时钟，已验证）。** 在同一 World 内通过 `timeofday` 跳时、播放和暂停。
运行 `py -3 -B tool/validation/verify_atmosphere_runtime.py --exe build-uds/bin/main_game.exe --output artifacts/uds-time-clock-02 --time-clock`。
双线程回归验证白天播放改变 80 个采样点、午夜无残留日光、暂停画面稳定、以及跨午夜正常回绕。
本次只发生一次场景加载烘焙；运行时更新在主帧命令缓冲录制。RTX 3080 的一组 120 帧采样中，
`environmentUpdate` 平均 `0.24 ms`，包含天空更新和分帧 IBL，不代表单次重建的峰值。

**日月星历检查点。** Astronomy Engine 2.1.19 替代有 UTC 日期和经度的场景中的简化太阳轨迹，
无日期场景保留原行为。`tool/validation/verify_celestial_ephemeris.cpp` 对照 Skyfield 1.55 / JPL DE421
的三个无折射站心观测，方位、仰角最大偏差 `0.0014°`，亮面比例最大偏差 `0.0054` 个百分点；
相邻日期与 UTC 日偏移得到一致结果。`SC_uds_celestial` 实机可见白天日月同框。
实时验收以 `verify_atmosphere_runtime.py --celestial` 分别检查白天主光、近满月接管和日月都落下。
Horizons 在线接口超时，数值基准使用本地 DE421 星历。

**夜景检查点（已验证）。** `verify_atmosphere_runtime.py --night-sky` 验证星点随 UTC 移动、
光晕出现在月盘外，且白天开关前后的采样像素一致。无月与近满月山脉使用同一机位和曝光。
星空使用 72 颗 J2000 亮星，月晕是背景前向散射近似，不改变场景照明。

**单层体积云检查点（已验证）。** `SC_uds_volumetric_cloud` 使用四分之一宽高的云缓冲、
世界空间程序化密度、场景风和日月受光。运行
`py -3 -B tool/validation/verify_atmosphere_runtime.py --exe build-uds/bin/main_game.exe --output artifacts/uds-cloud-02 --volumetric-cloud`
复验晴空、开云、相机平移 1.2 km、近满月开关云五组。双线程常规 Vulkan 校验通过；
云改变 1903 个天空采样点，平移后 1581 个采样点变化，前景采样点均未变，月光下有
1405 个天空采样点变化。在 1280×720 的一组 120 帧采样中，云步进平均 `0.30 ms`，
含深度感知上采样的空中透视合成总计平均 `0.05 ms`。本检查点不含云影和时域重投影。

**地面云影检查点（已验证）。** `SC_uds_volumetric_cloud` 开启 `groundShadows`，只衰减主太阳
直射光。`verify_atmosphere_runtime.py --cloud-shadows` 使用相同相机与曝光，以 30 FPS 限帧比较
关闭、开启、加速风，以及仅 IBL 的开关对照。1280×720 双线程实机截图中，开启后 4656 个地面
采样点达到变暗阈值，加速风使 5097 个地面采样点达到变化阈值，云影开关不改变天空或仅 IBL 的
采样点。测试风速仅用于放大短时间内的移动，场景仍使用 250 cm/s。常规 Vulkan 校验通过，
本次未启用同步校验。

**地面云影 GPU 开销。** RTX 3080、1280×720、Release `main_game`、双线程，关闭 Vulkan
校验和场景风，固定机位与曝光，仅切换 `groundShadows`。用 `--gpu-stats` 和
`VL_GPU_TIMING_RAW=1` 按关、开、开、关运行四轮；每轮跳过前 60 个有效样本，取随后
120 帧。`deferredLighting` 平均由 `0.080 ms` 升至 `0.171 ms`（`+0.091 ms`），
`volumetricCloud` 仍约 `0.29 ms`。这是带 GPU 时间戳的单 pass 对照，不是整帧耗时增量。
本场景先保留逐像素积分；目标硬件、高分辨率或大面积地表压测显示光照超预算后，再评估云影缓存。

### Phase 0：环境链路稳定化（2–4 人周）

目标：让动态天空成为可持续更新的基础，而不是每帧全量重建环境。

- [x] 完成 environment cubemap、SH、prefilter 的职责拆分
- [x] 增加 `EnvironmentUpdateState` 和 dirty 标记
- [x] 实现 cubemap face、prefilter mip 和 SH 的更新游标
- [x] 支持旧资源在新资源完成前继续提供采样
- [x] 增加 compute-to-compute、compute-to-fragment 和 UBO 可见性验证
- [x] 用 Tracy/NVTX 记录每类环境更新的 GPU 时间
- [x] 验收 validation layer 未报告 layout、access 和 lifetime 错误

完成记录（2026-08-11）：

- 默认预算为每帧 1 个 cubemap face、1 次 SH、1 个 prefilter mip 和 1 次 commit
- 程序化 cubemap 与 prefilter 使用稳定 active image 加独立 pending image
- SH 每代际只计算一次，再把 144 字节结果广播到全部 swapchain Global UBO
- `--environmentstress` 由 `RuntimeTestHooks` 持有状态机，通过 CommandBus 验证连续参数 dirty、旧 active 资源窗口、稳定 descriptor 身份和四类 GPU timestamp
- 最终验收通过 `cmake --build build -j`、300 帧 smoke、3 次环境更新、3 次 UDS 场景重载、6 次 resize、6 次 render graph 重载和 2 次 HDRI 场景重载；全部退出码为 0，未出现 validation layer 错误
- 本机 Debug 构建最后一次环境样本为 cubemap `0.005888 ms`、SH `0.012288 ms`、prefilter `0.041728 ms`、commit `0.016320 ms`

### Phase 1：Time of Day 与天空控制（3–5 人周）

目标：完成可连续运行的昼夜系统，并保证光照方向一致。

- [ ] 新增 `TimeOfDayState`
- [ ] 支持时间倍率、暂停、跳转和循环
- [ ] 支持太阳方向曲线和主 Directional Light 同步
- [ ] 增加月亮方向、月相和基础星空
- [ ] 将太阳强度、颜色、曝光和环境强度纳入昼夜曲线
- [ ] 统一天空太阳、直接光、CSM 和阴影方向
- [ ] 添加时间和太阳方向运行时命令
- [ ] 验收日出、正午、黄昏、夜晚四个固定时间点

### Phase 2：物理大气与雾（5–7 人周）

目标：从艺术化天空升级到可解释的物理大气和场景空间雾效。

- [ ] 实现 transmittance LUT
- [ ] 实现 multi-scattering 或等价近似
- [ ] 实现 sky-view LUT
- [ ] 接入 Rayleigh/Mie 参数和太阳低角度变化
- [ ] 实现 height fog 和 distance fog
- [ ] 实现 aerial perspective 与 scene depth 合成
- [ ] 处理天空、雾、方向光和曝光之间的能量关系
- [ ] 增加大气 LUT 重建的 dirty 和分辨率质量档位

### Phase 3：云系统（2D 先行，体积云后置）

#### Phase 3A：2D 云层（2–3 人周）

- [ ] 增加云量、云层高度、覆盖率、软边和风向参数
- [ ] 支持云层 UV 漂移和多频噪声
- [ ] 支持太阳照明、边缘透光和基础银边
- [ ] 输出云遮挡率供太阳光和环境光使用
- [ ] 允许在低质量档位保持 2D 云层

#### Phase 3B：体积云（8–12 人周）

- [ ] 增加 3D 噪声/体积纹理资源链路
- [ ] 实现 weather noise、shape noise 和 detail noise
- [ ] 实现低分辨率云体 ray marching
- [ ] 实现深度感知上采样
- [ ] 实现时域重投影和历史颜色管理
- [ ] 实现云层光照、透射和银边
- [ ] 实现云阴影纹理或云阴影采样
- [ ] 支持云层高度、厚度、风速、密度和覆盖率
- [ ] 增加云体 debug view：密度、步进、重投影权重和阴影

### Phase 4：Weather State 与天气预设（3–4 人周）

目标：让所有环境效果由同一份天气状态驱动，而不是各自维护参数。

- [ ] 定义 `WeatherPreset`
- [ ] 定义 `WeatherState` 和 `WeatherStateGPU`
- [ ] 定义 clear、cloudy、overcast、foggy、rainy、storm preset
- [ ] 实现状态之间的平滑过渡和过渡曲线
- [ ] 统一驱动天空、云、雾、风、降水、IBL 和地表湿润
- [ ] 增加天气 JSON schema 或最小运行时校验
- [ ] 增加天气切换、强度和过渡时长控制台命令

### Phase 5：降水与地表反馈（8–12 人周）

#### 降水

- [ ] 建立通用 GPU 粒子或 billboard 降水系统
- [ ] 支持雨、雪两种基础粒子
- [ ] 支持风向、风速、重力和视距
- [ ] 支持相机跟随发射区域和远近质量档位
- [ ] 支持基础地面/天空遮挡
- [ ] 预留雾、尘土和碎片的共用粒子接口

#### 地表

- [ ] 增加全局 wetness、puddle、snow 和 ripple 参数
- [ ] 修改 PBR 材质的 roughness、specular 和 base color 响应
- [ ] 为材质提供可选 wetness mask 和 puddle mask
- [ ] 增加地面雨滴、积水和涟漪的基础表现
- [ ] 评估是否需要屏幕空间湿润 mask 或独立 accumulation texture
- [ ] 验收天气过渡时天空、云、雾、地表反馈方向一致

### Phase 6：雷暴、工具和性能收敛（5–8 人周）

- [ ] 实现闪电事件、曝光响应和局部光照变化
- [ ] 增加 Weather Debug View
- [ ] 显示当前天气状态、时间、风、云和降水参数
- [ ] 显示环境 IBL face/mip/SH 更新进度
- [ ] 增加低、中、高、电影级质量档位
- [ ] 增加运行时开关：云、雾、降水、湿润、闪电和 IBL 更新
- [ ] 建立固定天气场景和固定时间点截图回归
- [ ] 使用 Tracy/NVTX 验证 CPU/GPU 时间、显存和更新抖动

## 5. 推荐里程碑

### M0：动态环境基础

完成 Phase 0。

验收：程序化天空参数变化不会导致每帧无界的 IBL 重建，背景和 IBL 可以延迟收敛且没有 Vulkan 同步错误。

### M1：可玩的 UDS Lite

完成 Phase 1、Phase 3A 和 Phase 4 的最小子集。

验收：可以在 JSON 或控制台中运行：

```text
晴天 → 多云 → 阴天 → 雾 → 小雨 → 暴雨 → 雨后放晴
```

天空颜色、太阳方向、主光阴影、云量、雾和 SpeedTree 风动能够同步变化。

### M2：UDS 天空核心

完成 Phase 2 和 Phase 3B。

验收：物理大气和体积云可以在至少一个中等质量档位运行；云体具备时域稳定性、云阴影和与场景深度的一致合成。

### M3：UDS + UDW 视觉核心

完成 Phase 5 和 Phase 6。

验收：天气循环中天空、云、雾、IBL、风、降水、湿润材质和闪电能够统一过渡，并能在运行时观察性能预算和派生资源状态。

## 6. 验收标准

### 视觉一致性

- [ ] 天空背景与 environment cubemap 朝向一致
- [ ] 太阳盘、Directional Light、CSM 阴影方向一致
- [ ] 日出、正午、黄昏、夜晚有明显且稳定的视觉差异
- [ ] 云、雾和降水受天气状态统一控制
- [ ] 金属反射、非金属环境漫反射和场景曝光保持一致
- [ ] 雨后地表湿润不会只改变颜色而破坏能量关系

### 性能与稳定性

- [ ] IBL 不因每帧天气变化而全量无条件重建
- [ ] 体积云具备明确分辨率、步数和时域质量档位
- [ ] 降水粒子具备数量、距离和屏幕占用预算
- [ ] 云、雾、降水、湿润均可独立关闭
- [ ] GPU 时间、显存占用和历史资源数量可观测
- [ ] 无 validation layer 的 layout、barrier、descriptor 和 resource lifetime 错误

### 数据与工具

- [ ] 场景 JSON 可以描述初始时间和天气预设
- [ ] 运行时命令可以切换天气、时间、风力和质量档位
- [ ] 天气状态支持可重复 seed
- [ ] 固定场景可以执行截图和性能回归
- [ ] 新增 scene/material/weather 字段有对应文档和校验

## 7. 主要风险

| 风险 | 影响 | 缓解方式 |
| --- | --- | --- |
| 体积云缺少 3D 纹理和时域基础 | 高 | 先完成历史资源、重投影和 3D 纹理链路，再做云体细节 |
| 动态 IBL 全量更新成本过高 | 高 | Phase 0 先做 dirty、预算、分帧和旧资源保留 |
| 缺少通用粒子系统 | 高 | 降水先做专用 GPU billboard，稳定后再抽象通用粒子接口 |
| 材质没有全局天气参数集合 | 高 | 新增独立 WeatherStateGPU，避免把参数继续塞入 UBOGlobal |
| 视觉质量依赖大量内容资产 | 中 | 第一版使用程序化噪声和少量可替换测试纹理 |
| 质量档位和 GPU 预算不明确 | 中 | 每个 pass 从第一版开始记录 GPU 时间和资源规模 |
| 试图复制 UE 编辑器体验 | 高 | 第一阶段只提供 JSON、控制台和 Debug View |

## 8. 第一批实现任务

建议下一轮实际编码只做以下内容，不直接进入体积云：

- [x] 创建 Phase 0 的独立执行清单
- [x] 统计当前 procedural sky、SH 和 prefilter 每帧 GPU 时间
- [x] 将环境资源更新改成 dirty 驱动
- [ ] 增加 `TimeOfDayState` 的最小数据结构
- [ ] 增加 `WeatherState` 的最小数据结构
- [x] 将 Sky Pass 背景显示与 IBL 派生更新解耦
- [ ] 增加 clear、cloudy、rainy 三个最小天气 preset
- [ ] 添加固定时间点和天气切换的截图回归场景

Phase 0 和最小状态结构完成后，再根据实际 GPU 时间决定先做 2D 云层还是物理大气 LUT。

## 9. 未决决策

- [ ] 第一版天空采用物理大气为主，还是艺术化模型为主
- [ ] 体积云噪声使用离线 3D 纹理、运行时生成，还是二者混合
- [ ] 降水先实现专用系统，还是先建设通用 GPU 粒子基础设施
- [ ] wetness/puddle 使用材质全局参数、屏幕空间 mask，还是额外地表 accumulation 资源
- [ ] 是否需要月相、星空、银河和极光
- [ ] 是否需要局部天气体积、室内排除和地形遮挡
- [ ] 目标硬件、分辨率和各质量档位的 GPU 时间预算

## 10. 参考与关联文档

- `documents/plan/rendering/sky-pass-environment-roadmap.html`
  - 当前程序化天空、Sky Pass、GPU 派生环境和分帧更新学习路线
- `documents/plan/rendering/weather-gi-long-term-roadmap.html`
  - 天气、雾、云、降水、湿润材质和 GI 的长期路线
- `documents/plan/rendering/environment-cubemap-ibl-unification-plan.md`
  - HDRI、程序化天空、environment cubemap、SH 和 prefilter 的统一执行计划
- `documents/contracts/descriptor-imageinfo-management.md`
  - 环境纹理和 descriptor image info 的生命周期约束
- `documents/contracts/texture-asset-json-v1.md`
  - 后续 3D 噪声和天气纹理资源格式扩展时需要参考的纹理资产契约
