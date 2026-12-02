# 同参数四束真实动作回放

在肩部线段接触和负曲率步长限制通过单束 Walk 后，扩大到四根现有发束：
Idle 的 `16407`、`16450`（约 30 / 17 cm），Walk 的 `16279`、`16284`
（约 44 / 34 cm）。不同长度的补充样本从之前的几何候选中预选；
这不是全发型的随机抽样，也不是多束耦合。

保持原稿的零载荷杆形与 1× 名义刚度，不加回稿力、角度限制或摩擦。
根和胶囊同动，肩部使用线段接触，其他胶囊仍按节点；
沿用各动作的回放窗、0.5 s 静置和 0.16 s 平滑起播，各用 4 和 2 ms。

记录求解是否完成、已接受步的实体净空和持续承重/离开事件。允许接触弯折，
只记录角度，不以其大小判输赢。因来自刚性原稿的几何事件只是预筛，
实际动态发束不发生接触时不能记为一次验证通过的脱离或再接触。

## 结果

| 发束 | 名义长度 | 4 / 2 ms | 肩部接触 |
| --- | ---: | --- | --- |
| Idle `16407` | 30.4 cm | 完成 / 完成 | 两组都脱离 |
| Idle `16450` | 17.0 cm | 完成 / 完成 | 片段结束时仍承重，约 0.144 mN |
| Walk `16279` | 43.6 cm | 完成 / 完成 | 两组都脱离 |
| Walk `16284` | 33.9 cm | 140/420 步 / 完成 | 4 ms 未完成；2 ms 比长束更晚脱离 |

全部接受步保持肩部整段实体净空，最小约 0.497 mm。其余胶囊只能宣称
自由节点净空。四条完整 2 ms 回放都出现了持续承重，但没有观察到持续再接触。
`16284` 的 4 ms 拒绝步在起步后的仿真 0.564 s，最终缩放残差约 `5.87e-9 J`，
高于 `1e-10 J` 门槛，且能量中心差分与最大解析梯度分量吻合。未放宽残差或重置，
报告保留有效前缀。建议下一轮用有预算的局部半步重试（4 ms 首试、必要时 2×2 ms），
检查能否补齐失败且不改变已通过组；随后才继续摩擦或 GPU 迭代预算。

报告：`artifacts/hsu-animated-segment-batch-20261127/summary.json`。
两根 Walk 的固定纯白 2 ms 回放：`artifacts/walk-segment-multi-guide-20261127.gif`。

## 重跑

```powershell
cmake --build build --target vl_hsu_hair_behavior -j 4
build/bin/vl_hsu_hair_behavior.exe artifacts/hsu-animated-segment-batch-replay --groom-animated-segment-batch `
    ../VukanLearnResources artifacts/hair-bone-motion-replay-source-20261126.json
```
