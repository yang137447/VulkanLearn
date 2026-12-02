# UE 4.27 经典 Subsurface 运行时

> 状态：**当前契约**（Forward-only 已实现）。

`M_subsurfaceUe4.json` 使用 `ShadingModel: Subsurface`（ID 2）与固定选择器
`VL_SUBSURFACE_UE4=1`。只支持 `ForwardOpaque`；不写 GBuffer，不支持 deferred、
透明混合、`Subsurface Profile`、屏幕空间扩散、厚度透射或面积灯。

## 材质接口

| 输入 | VL 参数或贴图 | 语义 |
| --- | --- | --- |
| Base Color | `u_tintColor.rgb`、`albedoMap`、可选顶点色 | 线性相乘，进入 Default Lit 的漫反射/金属底色 |
| Roughness / Metallic / AO | `u_pbrFactors.xyz` 或 `pbrParamMap.rgb` | AO 同时压间接光和 Subsurface 的补底项 |
| Specular | `u_specular` | 电介质 `F0 = 0.08 × Specular` |
| Normal | `normalMap` | 同时进入 Default Lit 高光和补底项的 `N·H` |
| Emissive | `emissionMap`、`u_emissiveStrength` | 场景线性自发光，不属于透光项 |
| Subsurface Color | `u_subsurfaceColor.rgb` | 线性 RGB；只乘逐灯 `Transmission`，不替换 Base Color |
| Opacity | `u_opacity` | 0–1；即使 `ForwardOpaque` 也参与着色，不是混合透明度 |

贴图由对应 `USE_*_MAP` 开关启用，顶点色由 `USE_VERTEX_COLOR` 启用。未开启贴图时使用常量。
材质实例只能覆盖非默认值；重复 M_ 默认值会被 `MaterialInstanceValidator` 拒绝。

## 直接光

以 UE 4.27.2 `ShadingModels.ush::SubsurfaceBxDF` 的桌面非面积灯路径为基准。每个显式光源先走
Default Lit 的 diffuse/specular，再单独累加 `Transmission`：

```text
i = pow(saturate(dot(L, -V)), 12) * lerp(3, 0.1, Opacity)
b = AO * saturate(Opacity * dot(N, H) + 1 - Opacity) / (2 * PI)
Q = SubsurfaceColor * lerp(b, 1, i)
Lighting.Transmission += lightRadiance * Q
```

- `i` 只夹点积，不夹整个结果；低 `Opacity` 时外插，和 UE 源码一致。
- `Transmission` 不再乘 `NoL`，因此背光面也能收到这一项；这是模型选择，不是漏写。
- `AO` 只进入 `b`，不压 `i`；`AO=0` 时背光峰仍在。
- 方向、点、聚光和 GPU 粒子灯复用同一条 VL 显式灯管线。CSM 只作用于方向光，局部光使用各自的阴影；
  面灯（`squareAreaLight`）不在本模型支持范围内。
- `L == -V` 时半程向量退化。UE 源码直接 `normalize(V + L)`；VL 在 `dot(H,H)` 过小时把极限取为
  `NoH = 0`，让补底项消失并保留背光峰。这是 VL 的健壮性补丁，不声称复刻 UE 的未定义行为。

## 间接光

间接漫反射沿用 UE Legacy 的语义：把 `SubsurfaceColor` 加进漫反射色。

```text
indirectDiffuse = SH_Irradiance / PI * (BaseColor * (1 - Metallic) + SubsurfaceColor)
indirectSpecular = Default Lit 的预滤波环境 + BRDF LUT
finalColor = Emissive + DirectLighting + IndirectLighting * AO
```

间接光不评估 `i` 或 `b`，也不做屏幕空间扩散。没有直射或环境入射光时，`SubsurfaceColor`
不会自行发亮。

## 离线参考

`source/render/offline/core/models/ue4Subsurface.cpp` 提供同一公式的 CPU 求值：

- `ue4SubsurfaceBrdf` 只返回 Default Lit 的 Lambert + GGX；
- `ue4SubsurfaceTransmission` 返回逐灯的透光项；
- 离线方向光把 `Brdf * NoL + Transmission` 相加，避免把透光项错误地塞进 `f * NoL`。

`tool/offline-core-tests/ue4_subsurface_gtest.cpp` 固定 `V=N` 的方向响应、`AO` 端点与
完全对向的稳定分支。`Maps/SC_ue4_subsurface` 是运行时冒烟场景，不是论文图对照场景。

## 与相邻模型的边界

- 不是 `Preintegrated Skin`：本模型没有 $(N\cdot L,o)$ 查表，也没有 `PreintegratedSkinBRDF` 资产。
- 不是 `Subsurface Profile`：本模型没有 profile ID、平均自由程、屏幕空间采样或厚度透射。
- 没有空间输运：厚球和薄片在同一参数下得到相同的方向响应；薄处透光只能靠几何和光照方向近似。
- 没有 deferred 支持：不要为它分配 GBuffer 通道，也不要把旧 `Subsurface` deferred 编码当成当前路径。
