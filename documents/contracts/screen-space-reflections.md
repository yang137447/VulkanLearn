# 屏幕空间反射（SSR）

> 状态：**当前契约**。范围为默认实时渲染图的不透明镜面与粗糙反射。

默认实时渲染图在 `forwardOpaque`、`sky` 之后做 SSR，在 `sceneColorCopyPass`
与透明物体之前写回 HDR `sceneColor`。这使玻璃折射能采到合成后的背景，
也避免把半透明、粒子、屏幕扰动、雾、编辑器网格和 UI 当成反射命中。

## 追踪与合成

- 接收者为可见的 Deferred `DefaultLit` 像素。`selectionMask.r` 保留选中状态；
  `forwardOpaque` 在 `.g` 标记覆盖当前像素的前向几何，SSR 因此不会借用被盖住的 GBuffer。
- `screenSpaceReflections` 解码 GBuffer A/B/C 并应用同一 DBuffer 覆盖，再从**本帧**
  `sceneDepth` 重建位置。参考路径用 48 个由密到疏的步进；Hi-Z 只跳过可证明没有
  前到后穿越的整组步进点。候选仍用原始深度做 5 次二分细化和厚度验证。
- 命中可来自 Deferred 或 Forward Opaque，由本帧深度决定。先用上一提交帧相机矩阵重投影；
  Deferred 命中如果有速度，则以命中像素的速度校正历史 UV。Forward 命中目前只有相机重投影。
  历史深度与预计深度不符时回退；沿深度显著移动的命中可能被保守拒绝。
- 粗糙度 `≤ 0.10` 仍沿镜面方向追一条射线，不做邻域或时域滤波。更粗糙时用
  GGX 可见法线分布采 8 个方向，采样相位随帧变化；每条射线各自追踪并从
  `ssrHistoryColor` 取线性 HDR。未命中仍占采样分母，因而直接降低覆盖率。
  方向采样是粗糙入射辐亮度的实时近似，不是逐样本的完整 BRDF 积分。
- `screenSpaceReflectionsResolve` 对粗糙反射做 3×3 边缘感知空间滤波，再在**接收面**
  处重投影上一帧滤波结果。同一接收面的深度、法线、粗糙度不匹配，或当前邻域全无命中时，
  不用旧结果；历史按当前邻域的颜色范围夹紧，覆盖率变化也会降低历史权重。
  不追踪旧倒影中每条射线的独立运动态，快动目标仍可能残影。
- 取色不读上一帧最终画面或 SSR 合成结果。粗糙度和双帧屏幕边缘决定覆盖率。
  命中颜色经接收者的环境 BRDF 和 AO 加权，只替换相同覆盖率的间接镜面 IBL，
  不改变直接光、漫反射和自发光。无有效覆盖或材质调试视图开启时保持原色。

## Hi-Z 深度界限

`ssrDepthPyramid` 在 `sky` 之后、反射追踪之前执行一次 compute dispatch。每个工作组从
本帧 `sceneDepth` 取一个 16×16 深度区域，在共享内存归约出 `2×2`、`4×4`、`8×8`、
`16×16` 四层最近/最远设备深度。普通 Z 下分别取 `min` / `max`；不是平均值，也不是 HDR
颜色 mip。每张 acquired image 有一张 `ssrDepthBounds`（`RGBA32F` 的 RG），四层分别写入
原生 mip 0–3。mip 0 的宽高各为场景尺寸除以 2、向上对齐到 8；末行末列超出原图的采样
钳位到边缘。这样奇数分辨率的边缘 tile 不会因原生 mip 向下取整而丢失。
计算着色器绑定四个单 mip 写入视图，各层仍从工作组共享内存归约；追踪绑定全 mip 采样视图，
用 `texelFetch(depthBounds, tile, mip)` 直接选择层级。

追踪对原步进序列按组检查：只有当两个端点落在同一个对齐 tile，且整段可证在最近深度之前，
或已在几何后方且整段都在最远深度之后，才省略该组原始深度采样。不能证明时仍逐点检查。
它不改命中接受规则，也不提高固定步进的几何采样预算，因此不能修复基线已有的漏判。
尺寸任一边小于 4 像素时自动走参考路径。

RenderGraph 拒绝未建图或已被后续深度写入作废的金字塔，并负责 depth attachment → compute
读取和全 mip storage 写入 → fragment 读取的布局与同步。图重建时重建 descriptor，旧 owner 按 GPU
epoch 退休；修改计算 shader 后需重建渲染图来替换它的 pipeline。

## 历史与资源

`ssrOpaqueColorPass` 保存本帧**合成前**不透明 HDR。RenderGraph 分开拥有两类历史，
每个历史资源仅一张单采样图像，不按 acquired image 索引：

- **历史取色**：`ssrHistoryColor`、`ssrHistoryDepth` 由追踪 pass 使用，在射线命中
  处重投影后验证深度、读取颜色。
- **反射滤波**：`ssrHistoryReflection`、`ssrHistoryReceiver` 由合成 pass 使用。
  当前反射结果用预乘辐亮度 RGB 和覆盖率 A 表示；接收面记录八面体法线、粗糙度和对数视距。

`historySource` 必须有同尺寸同格式的已存储源。历史图自身不能作 attachment，且仅有一个
`postProcess` 消费；当前源必须是这个 pass 的采样输入，或这个 pass 存储的非 MSAA 输出。
pass **先读后采集**：完成后在 graphics queue 转入 transfer layout，将当前源拷入历史，
再恢复原布局。两阶段均不会在同一 pass 读写同一图像。

CPU 仅在实际提交录制了采集的常规着色帧后发布历史有效性。新图（含 resize/reload）、换场景、
离线帧、材质调试帧或投影发生变化后不读旧历史；相机位移至少 500 cm 或朝向点积不大于 0.85
时按切镜处理。时域滤波不参与 Hi-Z 的跳过判定。

## 验证入口

- `vl_renderer_backend_tests --gtest_filter=ScreenSpaceReflectionsGraph.*`
- `build\bin\main_game.exe --initial-scene Maps/SC_screen_space_reflections/SC_screen_space_reflections.json --exit-after-frames 12 --worker-thread-count 2 --no-dev-ui`
- 探针左侧是 `0.08` 镜面，右侧是 `0.35` 粗糙金属。判断粗糙反射时比较倒影边缘过渡，
  不能只比较亮度。
- `MI_screenSpaceReflections.json` 的 `u_ssrParams` 默认 `[1, 0.60, 1600, 12]`，
  依次为强度、粗糙度上限、最大追踪距离（cm）和厚度容差（cm）；强度为 0 关闭 SSR。
- `MI_screenSpaceReflectionsResolve.json` 的 `u_ssrHistoryWeight` 默认 `0.82`，
  设为 0 只保留空间滤波，不影响历史 HDR 取色。
- `MI_screenSpaceReflections.json` 的 `u_ssrUseHiZ` 默认 `1`，设为 `0` 切回固定步进；开关只切换追踪，
  建图 pass 仍在渲染图。比较 `--gpu-stats` 的 `ssrDepthPyramid + screenSpaceReflections`
  与固定步进的 `screenSpaceReflections`，另外单独比较命中画面。
