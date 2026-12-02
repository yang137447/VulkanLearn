# Walk 多束回放：拒绝后局部半步重试

固定同一批 Idle / Walk 四根发束、原稿杆形、1× 名义刚度、无摩擦、肩部线段接触、
负曲率时的 Newton 步长限制。仍以 4 ms 正常首试，不修改残差、每次 Newton 预算、
动画轨迹或阻尼。此前的固定 4 ms 与 2 ms 回放保存为对照。

拒绝时，从上一接受端点的完整状态重试一次：首个 2 ms 使用真实轨迹中间姿态，
次个 2 ms 使用同一名义端点。两次都通过才发布端点；拒绝时既不推进名义步，
也不发布半步位置或重置速度。对成功的中间半步，按同一几何检查肩部整段与其他
胶囊的节点净空，并计入全程最小值。事件统计仍按 4 ms 名义网格计算。

不递归切分、不设全局更小步长；一次失败最多增加两次非线性求解。这个计数不是
GPU 帧时间，也不说明这些首试失败能在生产规模下承受。

## 实测

四条 4 ms 回放全部完成，共 2580 个名义步、2582 次非线性求解。
原先已完成的三个发束无重试，导出的逐帧轨迹与旧结果完全相同。
`16284` 在原失败的第 141 步（回放 0.564 s）触发唯一一次重试，
两半步都通过，之后恢复 4 ms；该束 420 名义步共试求解 422 次。
重试前的轨迹与旧有效前缀逐点相同。

中间半步对肩部实体最小线段净空约 0.499 mm；全程无肩部线段穿透，
其他三个胶囊仍只承诺节点净空。该束的持续脱离事件与固定 2 ms 相差约 1.9 ms
（各自按名义采样网格计），末帧中心线最大点差约 1.24 mm。
有限重试在这批离线数据上补齐了缺口，不代表 GPU 性能或大规模失败率。

完整报告：`artifacts/hsu-animated-segment-half-retry-20261127/summary.json`。

## 重跑

```powershell
cmake --build build --target vl_hsu_hair_behavior -j 4
build/bin/vl_hsu_hair_behavior.exe artifacts/hsu-animated-segment-half-retry-replay --groom-animated-segment-half-retry `
    ../VukanLearnResources artifacts/hair-bone-motion-replay-source-20261126.json
```
