# UE 4.27 经典 Cloth 运行时

> 状态：**当前契约**（已实现）。

`M_clothUe4.json` 使用 `ShadingModel: Cloth`（ID 8）与固定选择器 `VL_CLOTH_UE4=1`。
只支持 `ForwardOpaque`，默认双面；不写 GBuffer，不支持透明、遮罩裁剪或 UE AreaLight。
Ashikhmin 仍是独立的离线对照；本交付不引入原研究分支的实时 Ashikhmin 展示关卡。

## 材质接口

| 输入 | VL 参数或贴图 | 语义 |
| --- | --- | --- |
| Base Color | `u_tintColor.rgb`、`albedoMap`、可选顶点色 | 线性相乘 |
| Roughness / Metallic / AO | `u_pbrFactors.xyz` 或 `pbrParamMap.rgb` | 贴图启用时替换常量；Roughness 两个镜面瓣共用，求值下限 0.02 |
| Specular | `u_specular` | 电介质 `F0 = 0.08 × Specular` |
| Normal | `normalMap` | 沿用 PBR 切线空间法线输入 |
| Emissive | `emissionMap`、`u_emissiveStrength` | 贴图乘场景线性倍率 |
| Fuzz Color | `u_fuzzColor.rgb`、`fuzzColorMap.rgb` | 线性相乘，颜色贴图可由 sRGB 格式硬件解码 |
| Cloth | `u_cloth`、`clothMap.r` | 常量乘线性遮罩，限制在 [0,1]；不是透明度 |

贴图由对应 `USE_*_MAP` 开关启用，顶点色由 `USE_VERTEX_COLOR` 启用。未开启贴图时使用表中的常量。

## 光照

直接光以 UE 4.27.2 `ShadingModels.ush::ClothBxDF` 和 `BRDF.ush` 的桌面非面积灯公式为基准：
裸 Lambert 加两个镜面瓣的线性插值。底层为 GGX + SmithJointApprox；绒毛为
InvGGX + Cloth visibility；两瓣均使用 UE 以绿色通道控制掠射值的 Schlick Fresnel。
光源辐亮度和正半球 `NoL` 只乘一次。`NoV<=0` 返回零和粗糙度下限与 VL 离线参考一致。
方向、点、聚光和 GPU 粒子灯复用 VL 显式灯管线；CSM 只作用于方向光，局部光使用各自的阴影。

间接漫反射使用 VL 的 SH 辐照度乘 `(DiffuseColor + Cloth × FuzzColor) / π`。
镜面间接光仍为 VL 的 GGX 预滤环境和 BRDF LUT，按 UE 的 Fresnel 掠射系数合成，
不对 InvGGX 单独卷积。材质 AO 对两个间接分量生效。这是 VL 的环境光近似，
不是 UE 天光与反射捕获的逐像素复刻。没有直射或环境入射光时，Fuzz 不会自行发亮。

`Maps/SC_ue4_cloth/SC_ue4_cloth.json` 为无环境光的三片褶皱布面对照，左至右
只改变 `Cloth`（0、0.5、1）。离线 `Ue4Cloth` 是非面积灯 BRDF 的数值参考。
