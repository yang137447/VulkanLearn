# 真实搭肩发束：不强制回稿的自然沉降

`24725` 是从真实 TFX 取出的约 287 mm 发束。这个试验不把“回到原稿坐标”
当作通过条件：原稿只用于测量偏移，先观察肩部仍在时能否自然停稳。

## 协议

- 保留上轮浅穿透清理后的初始中心线、固定根和受接触反力初始化的 Hsu 杆参数，
  弯扭刚度不超过名义的 4×。零初速，不主动施加扰动，不添加回稿力。
- 拟合的常量反力只用于初始内禀参数反解，前向求解中移除。
  实际受力是重力、杆内力与四个未修改的胶囊的单侧节点接触。
  沿用 0.5 mm 净空，只有进入净空时才产生罚力，系数 `2000 N/m`，无切向粘附。
- CPU 耦合隐式参考，4 ms 与 2 ms 各跑 4 s，胶囊接触使用解析能量梯度与 Hessian。
  整个试验记录净空，末 0.3 s 检查速度、漂移及肩部是否持续有反力。
  最大与 RMS 偏移是三维自由节点到其各自原稿位置的距离，不是屏幕轮廓面积。
- 这是单根发束的离线节点接触试验；不等于段连续碰撞、全发型、移肩或 GPU 性能。

## 结果与判断

两个步长分别完成 1000 / 2000 步，末 0.3 s 都无可测节点漂移且肩部持续承重
（末帧约 `0.377 mN`）。最深只进了约 `0.40 µm` 的 0.5 mm 净空层，
自由节点没有进入胶囊实体。两种步长的末态中心线最大差约 `0.00038 mm`。

但原稿偏移不能忽略：末态自由节点最大约 `66.52 mm`、RMS `48.96 mm`，
发梢约 `65.62 mm`；停稳不等于保住外形。这是在没有弱保形项的条件下
测出的基线。下一步先用弱保形做对照，量化能否压低轮廓偏差而不损害净空和停稳；
保形不是硬复位，也不要求美术提供逐束参数。

完整轨迹：`artifacts/hsu-supported-free-settle-relative-20261126/summary.json`。

## 重跑

```powershell
cmake --build build --target vl_hsu_hair_behavior hair_asset_tests -j 4
build/bin/vl_hsu_hair_behavior.exe artifacts/hsu-supported-free-settle-replay --groom-contact-settle ../VukanLearnResources
build/bin/hair_asset_tests.exe --gtest_brief=1
```
