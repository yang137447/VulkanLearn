# 环境派生资源分帧更新契约

> 状态：**当前契约**（实现已落地）。本文件描述系统**现在是什么**，每条可核对到源码、测试或`tool/architecture-boundary-audit.ps1` 的门禁规则；不含对未来行为的承诺——那些在 `documents/rationale/`。

## 1. 适用范围

本文定义当前已实现的环境派生资源更新规则，覆盖：

- 程序化天空 environment cubemap
- 9 项球谐系数（SH9）
- specular IBL prefilter cubemap
- dirty 代际、分帧预算、active/pending 资源切换
- Vulkan 可见性与 GPU timestamp 诊断

Sky Pass 的可见背景不属于低频派生资源。程序化天空背景直接读取每帧最新
`SkyParametersGPU`，而 cubemap、SH 和 prefilter 按本文规则渐进收敛。

`skyAtmosphere` 是实时环境类型。场景准备阶段在同一次 Vulkan 提交中先生成
`256×64` 透射率纹理，再生成 `192×128` Sky View 纹理，均为 `RGBA16F`。
`environment.atmosphere.multiScattering` 默认 `false`。启用时，在两者之间以 64 个球面方向
和每方向 48 步生成 `64×32 RGBA16F` 多重散射表，Sky View 以各向同性近似积分这部分辐亮度。
Sky Pass 按视线仰角和相对太阳方位采样只读 Sky View，生成和采样都使用场景初始相机
的世界 Y 高度（厘米转公里，钳制到 0–100 km）。同一 World 内相机移动和背景强度变化不重建 LUT。
`environment.atmosphere.sunElevationDegrees` 和 `sunAzimuthDegrees` 默认分别为 `45` 和 `0`，
方位从 `+Z` 朝 `+X` 增加。`environment.atmosphere.lighting` 默认关闭，此时只显示背景。
也可改用 `environment.atmosphere.timeOfDayHours`（`[0, 24)`）和可选的
`latitudeDegrees`（默认北纬 `35°`）。以春分日、`+X` 为东、`+Z` 为北推导太阳方向；
时刻模式与显式太阳仰角、方位角互斥。时钟默认暂停，运行时通过 `timeofday` 播放、
暂停、跳时或查询。播放时每累计至少一分钟太阳时发布一次新方向；跳时和暂停立即发布指定时刻。
天空与主光、CSM 消费同一份冻结太阳状态。天空重建录入主帧命令缓冲，复用透射率和多重散射表，
有高度雾环境项时也重建远天空光。帧录制不等待 GPU 完成。
开启后，World 准备阶段以海平面 Sky View 生成 `128×128` 的六面散射立方图；初始相机在
海平面之上时，单独烘焙海平面表。立方图作为现有 SH 与
镜面预过滤分帧调度的冻结输入。时钟播放期间，正在分帧烘焙的代际保留原始立方图输入；
提交之后，新一轮可用最新时刻补烘。IBL 因此可短暂落后于背景。
`environment.intensity` 缩放背景及其 IBL，不缩放方向光。
未指定日期时，`timeOfDayHours` 为简化模型的本地太阳时，主光使用太阳方向和海平面 RGB 透射率。
若同时指定 `utcDate`（`YYYY-MM-DD`，1900–2100）和 `longitudeDegrees`（东经为正），
`timeOfDayHours` 改为 UTC，播放跨午夜时日期递增，`timeofday set` 保留当前日期。
Astronomy Engine 2.1.19 计算带视差的海平面站心日月方向及视半径，不加大气折射。
月盘以月球到太阳的方向计算受光面，白天同样绘制，不用暗面遮挡天空。日月盘只进可见背景，不进 IBL。
启用 `lighting` 且存在作者主方向光时，太阳盘上缘落到几何地平线以下后，
月心在地平线上且大气外估算照度至少为 `0.001 lux` 时由月亮接管；否则天体直射为零。
月光照度用库的视星等估算，再施加海平面大气透射；CSM 使用同一光源快照。暮光、IBL 和
空中透视仍由太阳驱动。带日期的场景默认启用 `atmosphere.nightSky`：72 颗 J2000 亮星使用
站点与 UTC 的赤道坐标转本地地平坐标矩阵，在太阳仰角 −4° 到 −18° 之间渐显。
星点按星等加权、受大气透射和背景对比度衰减；不计算恒星自行。
地平线上的月亮按当前照度绘制近月前向散射近似，不生成月光天空 LUT。星点和月晕仅进入
可见背景；`nightSky: false` 关闭两者但保留日月盘和光照。此路径不模拟日月食、月面纹理或地照。
其他环境类型在该采样槽绑定有效的 2D 占位纹理，原有天空分支不采样它。

## 2. 职责边界

| 组件 | 当前职责 |
| --- | --- |
| `EnvironmentUpdateState` | 比较环境源快照，维护 requested generation 与 dirty |
| `EnvironmentUpdateScheduler` | 冻结 pending 快照，维护 face/SH/mip 游标、预算和 commit 阶段 |
| `ProceduralSkyCubeGenerator` | 按 face 写 pending cubemap，并在 commit 时复制到稳定 active cubemap |
| `EnvironmentIblBaker` | 对冻结 cubemap 执行一次 SH 投影、逐 mip prefilter，并提交 active IBL |
| `EnvironmentGpuTimer` | 按 swapchain image 管理 timestamp query，记录四类环境 GPU 时间 |
| `RenderSystem` | 观察 dirty、取得帧计划、按依赖顺序录制工作并发布诊断快照 |

调度器不拥有 Vulkan 对象，generator/baker 不决定代际推进。该拆分保证状态机、
资源生命周期和命令录制可以分别审查。

## 3. Dirty 输入规则

以下变化会创建新代际：

- 环境类型变化
- 程序化天空的 `SkyParametersGPU` 任一字段变化
- HDRI cubemap 的逻辑资源 key 或 generation 变化

以下变化不会创建新代际：

- 相机移动
- `environmentIntensity` 变化
- `prefilteredCube` 输出句柄变化

`environmentIntensity` 在 Sky 与 lighting 消费端统一相乘，因此不应重复生成
cubemap、SH 或 prefilter。

## 4. 分帧状态机

默认预算为：

- cubemap：每帧 1 个 face
- SH：依赖满足后执行 1 次
- prefilter：每帧 1 个 mip
- commit：依赖满足后执行 1 次

状态顺序为：

```text
Idle
  -> Cubemap(face 0..5，仅程序化天空)
  -> SphericalHarmonics(0/1)
  -> Prefilter(mip 0..N-1)
  -> Commit
  -> Idle
```

各类预算独立。若某一帧刚好完成最后一个 face，剩余的 SH 和 prefilter 预算
可以在同一命令缓冲中继续使用，但不会突破各自上限。

同一帧允许生成多个 cubemap face。每个 swapchain image × face 使用独立的参数
UBO/descriptor，避免命令提交前多次写同一映射内存导致所有 dispatch 读取最后一个
`faceIndex`。

## 5. 冻结快照与取消语义

新代际开始时，调度器按值保存 `EnvironmentSnapshot`。程序化 cubemap 每个 face
都读取该冻结快照，而不是读取随后可能继续变化的 frame-local Global UBO，避免
六个 face 来自不同天空参数。

若 pending 尚未完成时收到更新代际：

1. active generation 保持不变；
2. pending face、SH 和 mip 游标归零；
3. 新冻结快照替换旧快照；
4. pending 资源在同一 graphics queue 上建立读/写到覆盖写的 barrier 后复用。

旧任务不会清除新请求的 dirty。只有 generation token 与最新 requested generation
一致时，`EnvironmentUpdateState` 才允许完成 dirty。

## 6. Active / Pending 资源

程序化 cubemap 与 prefilter cubemap 都使用两份 image：

- `active`：graphics descriptor 长期引用的稳定对象；
- `pending`：compute 分帧写入的工作对象。

运行期不通过交换 `shared_ptr` 或批量更新 graphics descriptor 切代。完整 pending
结果在 commit 中复制到 active，因此所有已提交和将提交的 descriptor 始终引用同一
active image/view/sampler 地址。

首个代际完成前，active cubemap、active prefilter 和 Global UBO 的 SH 区间均初始化为
确定的黑色/零值，禁止采样未定义 layout 或未初始化数据。

HDRI 本身已经是完整输入，不经过程序化 cubemap face 阶段；其 SH 与 prefilter 仍然
使用相同 pending/active 提交流程。

## 7. Swapchain 与 SH 广播

SH 投影写入一份共享的 144 字节 pending buffer。commit 时只执行 buffer copy，
把相同 SH9 结果写入全部 frame-local Global UBO：

```text
一次 SH compute
  -> EnvironmentSHPendingOutput
  -> copy 144 bytes 到 GlobalUBO[0..swapchainImageCount-1]
```

因此 swapchain image 数量只影响很小的复制工作，不会导致 SH 重复投影。常规 CPU
Global UBO 上传显式跳过 `environmentSH` 区间，避免覆盖 GPU 已提交结果。
初始化时会校验 Global UBO 数量与 swapchain image 数严格一致，且每个 buffer range
完整覆盖 `environmentSH`；该约束禁止某个 frame-local UBO 漏掉代际提交。

## 8. Vulkan 同步契约

当前所有环境工作与 graphics pass 位于同一 graphics queue。关键依赖如下：

| 生产者 | 消费者 | 主要 stage/access 与 layout |
| --- | --- | --- |
| cubemap face compute | SH/prefilter compute | `ComputeShader/ShaderWrite -> ComputeShader/ShaderRead`，`General -> ShaderReadOnlyOptimal` |
| pending prefilter compute | commit copy | `ComputeShader/ShaderWrite -> Transfer/TransferRead`，`General -> TransferSrcOptimal` |
| 旧 active graphics 采样 | commit copy | `FragmentShader/ShaderRead -> Transfer/TransferWrite`，`ShaderReadOnlyOptimal -> TransferDstOptimal` |
| commit copy | 新 active graphics 采样 | `Transfer/TransferWrite -> FragmentShader/ShaderRead`，`TransferDstOptimal -> ShaderReadOnlyOptimal` |
| SH compute | SH 广播 copy | `ComputeShader/ShaderWrite -> Transfer/TransferRead` |
| SH 广播 copy | Global UBO 消费 | `Transfer/TransferWrite -> Vertex/Fragment/Compute Shader/UniformRead` |

对所有 swapchain Global UBO 的写入通过同一 queue 的 barrier 排在旧 uniform read 之后，
再排在后续 shader read 之前。当前实现不依赖跨 queue ownership transfer。

## 9. GPU 时间与进度诊断

每个 swapchain image 独占一组 timestamp query。该 image 再次 acquire 时，其 fence 已经
等待完成，CPU 可无阻塞读取上一轮结果，然后在当前命令缓冲中 reset 并复用槽位。

记录的产品为：

- cubemap face budget 总时间
- SH 投影时间
- prefilter mip budget 总时间
- active commit 与 SH 广播时间

时间戳根据物理设备 `timestampPeriod` 换算为毫秒，并保留 last、average、max 与
sample count。启用 Tracy 时，毫秒值同时写入对应 Tracy Plot；Vulkan debug region
保留在 RenderDoc/Nsight GPU 时间线上。

开发者 UI 显示 active/pending generation、当前阶段、face/SH/mip 进度、是否仍在使用
旧资源，以及四类 GPU 毫秒值。

## 10. 必须保持的约束

- 不得恢复“每个 swapchain image 各执行一次 SH 投影”的路径。
- 不得在 pending 未完成时让 graphics descriptor 指向 pending。
- 不得让分帧 cubemap face 读取会随帧变化的未冻结参数。
- 不得用 `environmentIntensity` 触发派生资源重建。
- 新增 queue 或 async compute 前，必须重新设计 ownership transfer 与跨 queue semaphore。
- 修改预算、资源数或提交顺序时，必须同步更新本文和对应的模块测试。
