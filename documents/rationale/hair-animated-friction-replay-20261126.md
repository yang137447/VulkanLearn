# 真实骨骼动作：多发束摩擦 A/B

使用骨骼几何审计选出的两个正净空夹具：Idle `16407`（1.70–4.60 s）和
Walk `16279`（0.75–1.85 s）。先固定起始姿态预跑 0.5 s，再连续播放所选段落，
不重置速度、位置或材料帧。没有帧间循环跳变。

保持相同的原稿静止弯扭、原稿段长、名义刚度、重力和阻尼。每组仅切换
无摩擦 / 迭代正则化 Coulomb `μ = 0.3`，以 4 ms 和 2 ms 回放。
实际 `Head_M` 运动驱动固定根点和根材料帧；四个骨绑定胶囊随骨骼移动。
重采样时旋转用 slerp、平移用 lerp。切向相对运动用同一胶囊表面点在
前后两步的刚体位移，包含旋转，而不是只用胶囊中心平移。

记录自由节点净空、肩部承重/脱离、相对滑移和相对头部原稿的偏移。
事件要求承重至少 `1e-6 N` 或净空至少 0.1 mm，并持续至少 25 ms；
短于 25 ms 的事件仍可能出现在峰值力或采样轨迹中。
动态新急弯沿用「绝对转角至少 30°且相对原稿增加至少 20°」。

这仍是离线逐束胶囊回放，不含自碰、连续段接触、真实手臂表面或 GPU 性能。

## 原速回放

8 组中只有 Idle、无摩擦、2 ms 跑完。它出现了一次持续承重与一次脱离，
没有观察到预期中的再接触，并在全程新增了最高约 50° 的转角；
重力沉降后的真实发束轨迹不能用刚性原稿选样的多次重叠替代。

Walk 四组都能完成静置，但均在首个有骨骼位移的积分步拒绝。
选中 Walk 时刻头根平移约 1.82 m/s，而静置时为 0；这个速度突变可能造成开场冲击。
Idle 的根速度仅约 0.061 m/s，仍有三组中止。拒绝原因为 Newton 迭代预算或线搜索，
不能用已经接受的前缀来推断完整动作的摩擦效果。所有接受步的节点尚未进入胶囊实体。

另跑 0.16 s 平滑起播对照：只改变从静止到原速的时间重参数化，不改采样轨迹、
夹具、摩擦或积分器。原速报告：`artifacts/hsu-animated-friction-20261126/summary.json`。

## 平滑起播对照

Idle 的无摩擦两档步长现在都能跑完，仍有约 50° 的新增转角、一次脱离、没有持续再接触。
有摩擦的两档都未跑完。Walk 四档现在能接受骨骼运动，却在起播后约 60–102 ms
达到 Newton 迭代预算，仍未跑完。起播突变确实影响结果，但移除它不足以让该求解器稳定回放。

因此本轮没有一对完整的动态摩擦 A/B，不据中止前的累计滑移判断哪种摩擦更好，也不做
实时或造型放行。下一步分开验证两个输入：运动根但关闭所有碰撞、和固定根但重放动胶囊；
记录拒绝步的能量与残差，避免把运动根的数值问题当成摩擦材质问题。
起播对照报告：`artifacts/hsu-animated-friction-ramp-20261126/summary.json`。

## 重跑

```powershell
cmake --build build --target vl_hair_bone_motion_audit vl_hsu_hair_behavior -j 4
build/bin/vl_hair_bone_motion_audit.exe ../VukanLearnResources artifacts/hair-pose-replay-source.json
build/bin/vl_hsu_hair_behavior.exe artifacts/hsu-animated-friction-replay --groom-animated-friction `
    ../VukanLearnResources artifacts/hair-pose-replay-source.json
build/bin/vl_hsu_hair_behavior.exe artifacts/hsu-animated-friction-ramp-replay --groom-animated-friction-ramp `
    ../VukanLearnResources artifacts/hair-pose-replay-source.json
```
