# 原稿名义刚度下的线段接触与撤肩

沿用 `16407`、Idle 1.70 s 的冻结姿态、原稿零载荷弯扭和段长、1× 名义刚度。
肩部使用整段接触，其余胶囊仍按节点，均不加弱保形或摩擦。
两组从同一净空开场沉降 0.60 s；一组保持肩部不动，另一组沿起始原稿发梢在
肩部的外法线反方向、平滑移动肩部 90 mm，历时 0.40 s，其余代理与根不动。
各以 4 ms / 2 ms 积分 3.5 s。撤肩从已经承重、**尚未要求完全停稳**的状态开始；
没有重置状态，不把静止组自然滑离误认成撤肩效果。

检查整段肩部净空、末次承重、相对撤肩前的发梢下降及横向摆动、最后 0.30 s
的全束速度/漂移。折角仅作为诊断，不是淘汰阈值。
这是单束简化撤支撑试验，不是人体实际肩臂动作或真实材料的刚度标定。

## 结果

四组全部跑完。0.60 s 时两组肩部承重约 0.233 mN。
撤肩后最后一次承重在 0.676–0.680 s，不移动肩部的对照也在 0.688–0.694 s
自然滑离；这里不能把脱离本身归功于撤肩。
撤肩组发梢最终下落 28.6–28.9 mm，横向最大摆幅 43.7–44.5 mm，
末 0.30 s 无可测漂移；两个协议的末态下降量几乎相同。
四组的肩部线段最小**实体**间隙均约 0.50 mm；其他胶囊仍只检查节点。
撤肩组最后留出了约 51 mm 的肩部额外净空，静止组约 4.9 mm。

这个样例允许接触弯折，不加硬就能摆动、脱离和重新停稳。接下来优先用
更多发束与真实动作检验同一刚度下的行为；旧 Walk 回放的拒绝步问题仍待解决，
这一组简化轨迹不能当作已修复、也不能作为实时验收。

报告：`artifacts/hsu-segment-withdrawal-20261127/summary.json`；
固定纯白对照：`artifacts/idle-segment-withdrawal-flat-20261127.png`。

## 重跑

```powershell
cmake --build build --target vl_hsu_hair_behavior -j 4
build/bin/vl_hsu_hair_behavior.exe artifacts/hsu-segment-withdrawal-replay --groom-idle-segment-withdrawal `
    ../VukanLearnResources artifacts/hair-bone-motion-replay-source-20261126.json
```
