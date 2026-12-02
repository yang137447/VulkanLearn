# 四轮胎实例化：抓帧证据与 VulkanLearn 验证方案

> 研究记录，不是运行时契约。原型使用独立场景及资产，原场景不改动。

## 抓帧里是怎么做的

RenderDoc 1.45 成功回放 `frame7596.rdc`。它是 D3D11 抓帧，不是 VulkanLearn 的 Vulkan 抓帧。
以下均为 `DrawIndexedInstanced(indexCountPerInstance, 4, firstIndex, 0, 0)`：

| Pass | EID | Mesh / section | 每实例索引数 | First index |
| --- | ---: | --- | ---: | ---: |
| `GBufferGeneration` | 1228 | `car_2013_001004.gim` / Sub0 | 6942 | 0 |
| `GBufferGeneration` | 1221 | `car_2013_001004.gim` / Sub1 | 2880 | 6942 |
| `ForwardPipeline::SceneTransparent` | 3721 | `mod_car_2014_lunzi_07.gim` / Sub0 | 5028 | 0 |
| `ForwardPipeline::SceneTransparent` | 3734 | `mod_car_2014_lunzi_08_2_pt.gim` / Sub0 | 2880 | 0 |

- **GBuffer：两个 section 各画一次四轮。** 两个事件使用相同的几何 VB、IB 和 VS/PS，
  但绑定不同的 albedo、normal、parameter 贴图，分别使用 `car_2013_3004*` 和
  `car_2013_1001*`。四个实例矩阵按顺序逐字节相同，不是两组不同的四轮。
- **实例流：** 两个 GBuffer draw 的 IA slot 4 均为 stride 48、step rate 1；
  `TEXCOORD5/6/7` 分别从偏移 0/16/32 读取 `float4`。VS 将这三个仿射行作用于
  `float4(localPosition, 1)`，每轮独立平移和旋转；不是四份几何，也不是从常量缓冲取矩阵。
- **透明轮组效果另外提交。** 两个 `UniformBatch` draw 也使用 slot 4 和 step rate 1，
  stride 56：前 8 字节为 `TEXCOORD3`，随后仍是 48 字节仿射变换。
  VS 会用 batch 数据索引常量缓冲里的参数，但位置仍由实例顶点流变换。
  读回四组平移后，能与 GBuffer 的四个轮位对应，顺序为 GBuffer 的 `2, 3, 0, 1`。

因此“一次画四轮”准确地说是**每 pass、每兼容的 mesh section / 材质批次只提交一次**。
不能把透明效果和 GBuffer 合成一个普通 indexed draw，也不能只把两个 GBuffer 范围拼接就
保留原贴图。若必须合成同一 pass 的两个材质段，需要统一 pipeline/材质绑定，例如用纹理
图集或数组和顶点材质选择；这不是四胎原型的先决条件。

## VulkanLearn 落地建议

已有 [静态网格实例契约](../../contracts/vegetation-instancing.md)：
一个 `mesh` 对象经 `instancesPath` 引用 `VEG_*.json`，`RendererMeshLoader` 按 section
建 renderable；`InstanceVertex` 通过 binding 1、`eInstance` 上传，`RenderableObject`
用实例数调用 `drawIndexed`。Base pass 使用 `uboM.model * instanceModel`。
保留现有 80 B ABI，不照搬抓帧的 48 B 打包。

`SC_car_showcase` 目前有四个独立的轮组 OBJ，胎体 `M_Wheel_Tread` 使用同一个材质实例，
每个 OBJ 的胎体都是 900 个面，但本地顶点包围盒不同：前后轴胎体沿轮轴方向宽约
0.255 m / 0.285 m。前后轴的刹车 section 面数也不同（1849 / 1356）。因此不能仅把四个
现有轮组换成同一个 OBJ 然后宣称视觉等价；相同面数也不足以证明四个胎体可用 TRS 精确互换。

1. **先验证胎体一 draw。** 从一个轮组导出保留原 UV 和法线的单 section 胎体，复用
   `MI_car_wheel_tread`；场景只放一个胎体 mesh + 四条 VEG 实例，轮心取原场景四个轮位。
   使用旋转处理左右朝向，先不使用负行列式镜像，以免单个 draw 共用的剔除状态导致一侧
   绕序相反。原四轮对象仅保留轮毂和刹车段，防止胎体重复绘制。这个原型验证 draw 合批，
   不要求前后轮宽完全一致。
2. **再决定是否要求原样。** 若四胎必须保留原状，先验证同胎体通过局部缩放与变换能否
   对齐轮廓、UV、法线和胎纹方向。不能对齐时，首选按前后轴拆成两个批次，各 `instanceCount=2`；
   若产品仍硬性要求一个 draw，再评估共享拓扑和逐实例几何变形，或重新制作四轮兼容资产。
3. **需要会转的轮子时再扩展。** 静态 `VEG` 不会逐帧更新。让 GT 发布四轮当前/上一帧
   局部变换，RT 向受帧 fence 保护的实例缓冲槽写入，共享基准网格。基准资产的 `base.vert`
   给前一帧位置使用同一个实例矩阵，不能表达独立的轮子滚动或转向速度；动态版应同时改
   motion vector、阴影及合并 bounds。四轮分别用 `车体 × 轮位/悬挂 × 转向 × 滚动`，
   而不是用一个模型矩阵一起转。

## 验收

- 同相机、同材质对比：基线仅数胎体 section 的 GBuffer draw，预期由 4 个
  `instanceCount=1` 变为 1 个 `instanceCount=4`；不把车身、轮毂、刹车或阴影算进去。
- Vulkan RenderDoc 确认胎体 draw 的索引范围只有一份、binding 1 有四条记录，
  Mesh Viewer 的 instance 0–3 分别落在四个轮位。检查其中一个轮子单独转向时，其余三个不动
  （静态原型用固定不同旋转；动态版再逐帧验证）。
- 检查轮胎正反面、法线贴图、轮心及接地、前后轮宽、阴影视图；保留原场景作视觉对照。
  Draw 减少只证明提交合并，不等于减少四轮的三角形数量，也不等于已经测得 GPU 提速。

## 初版原型结果

- 资源分支 `codex/tire-instancing-assets` 上的场景入口：
  `Maps/SC_car_showcase_tire_instanced/SC_car_showcase_tire_instanced.json`。
  从代码 worktree 可用 `py -3 tool/validation/build_tire_instancing_preview.py ../VukanLearnResources`
  重新生成。原型用左前胎体做共享网格，右侧绕 Y 轴转 180°，按原胎体的 X 轴包围盒
  匹配宽度和中心；不保证逐面、UV 或胎纹一致。
- 两个 Vulkan 抓帧均回放成功：基线 GBuffer EID 288/292/296/300 各提交 `2700 × 1`；
  原型 GBuffer EID 294 提交 `2700 × 4`，binding 1 是四条 80 B 记录。
  抓到的阴影 pass 中也由四个胎体 draw（EID 105/110/115/120）
  变成一个（EID 132）。两版均保持车身、制动件和轮毂独立。
- 对比截图使用同一相机、灯光和 EV100=10（原场景 EV100=0 会过曝）。
  截图 `comparison.png`、两份 `*_frame125.rdc` 和 `tire-draw-verification.txt`
  保存在代码 worktree 的 `artifacts/tire-instancing/`，不纳入 Git。
- 初版截图中两边都有白斑。原车漆回退到 `M_pbr` 后使用默认白色，并把旧车漆颗粒贴图
  直接作用在基础法线上。修正版对照 `comparison-corrected.png` 两边都使用相同的预览车漆
  （源车色的蓝色金属 DefaultLit，不使用颗粒图）和普通 Alpha Blend 玻璃。
  原场景和胎体的 albedo、normal、PBR 贴图引用不变。这不是 ClearCoat 或薄透射的复刻。

## 第二版：前后轴各一批，右胎镜像

- 场景入口不变。前、后轴各提取原左胎的 900 个面，保留各自的几何、法线、UV 和原胎面贴图；
  左轮正缩放，右轮局部 X 负缩放，不再旋转右轮或拉宽共享前胎。
- 胎体预览材质单独设置 `cullMode=None`，不加片元 `discard`；不透明表面照常进行深度测试
  和写入。`USE_AUTHORED_NORMAL_ORIENTATION` 避免双面材质误翻右胎外表面的法线；
  顶点模板用最终模型矩阵的行列式符号修正切线手性。
- 两份胎体 section 各有 60 条按位置合并后的边界边，并非独立闭合体。因此不把“实体”当作
  与硬件剔除总是等价的保证；内侧开口、近裁剪面和阴影偏移仍需单独检查。
- Vulkan `mirrored_frame125.rdc` 回放：GBuffer EID 310/314、抓到的阴影 pass EID 143/147。
  四次记录均为每实例 2700 索引、`instanceCount=2`、`NoCull`；binding 1 的局部 X 缩放分别
  为 `100` / `-100`。片元反汇编无终止调用。右侧对照图 `comparison-mirrored.png` 使用同一
  右侧相机、同一补光和同一预览车身材质，补光只用于截图对照。
