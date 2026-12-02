# Rod 实时档位筛查（2026-11-26）

这是单机诊断，不是质量或上线验收。代码基于 `1f2a6eb` 加当前工作树的姿态时钟和计时修正，
资源基于 `3867c90`。RTX 3080、Release、1280×720、2× MSAA、默认 120 Hz Rod 步长、
自适应子步、60 Hz 限帧、`--no-dev-ui`。场景为 Female Idle、零风；保留 40,334 根渲染发丝。
两组动力学用同一个动画、相机和 groom；只改模拟 guide 数及碰撞方式。所有输出场景均为派生资产。

## 240 帧筛查

数字是每次运行最后一条 `--perf-jsonl` 的 `hairSimulation` 滚动均值（ms），用于筛选，不是 P95。
双线程；2,000 根 SDF 档最后一条 FPS 为 14.08，且日志持续报告丢弃模拟时间。其他行最后一条
FPS 约为 60，但不代表稳态帧间隔都在 16.7 ms 内。

| 模拟 guide | SDF | 胶囊 |
| ---: | ---: | ---: |
| 16 | 3.56 | 2.44 |
| 32 | 4.03 | 2.67 |
| 64 | 3.86 | 3.02 |
| 128 | 4.93 | 3.17 |
| 256 | 6.75 | 4.16 |
| 2,000 | 46.01 | 未测 |

## 420 帧逐帧复测

两类样本各丢弃前 120 条，P95 取 nearest-rank。`renderInterval` 是 RT 帧间隔，
不是扫描输出或显示器呈现间隔。每档有 297–298 个有效的 GPU 样本。

| 档位 | 线程 | 头发 P50 (ms) | 头发 P95 (ms) | RT 帧间隔 P95 (ms) |
| --- | ---: | ---: | ---: | ---: |
| 胶囊 16 | 2 | 2.60 | 4.53 | 38.24 |
| 胶囊 32 | 2 | 2.46 | 4.55 | 39.30 |
| 胶囊 64 | 2 | 2.69 | 4.76 | 37.81 |
| SDF 16 | 2 | 2.47 | 9.35 | 38.58 |
| 关闭动力学、保留全 groom 蒙皮 | 2 | 0.117 | 0.125 | 37.42 |
| 关闭动力学、保留全 groom 蒙皮 | 1 | 0.117 | 0.120 | 37.51 |

没有动态档守住 3 ms P95。关闭动力学后仍有约每 15 帧一次的 30 ms 以上间隔，而且
单线程未消除；不能把整帧长尾全部算到头发或双线程模式上。源码的 shader 文件轮询默认周期
约为 250 ms，和双线程对照中的周期吻合，但本轮没有隔离轮询，不能认定它就是原因。
32/64 根胶囊可作为后续质量与降载实验输入，不是上线档；本轮没有急转、风响应或目标卡证据。

## 复现

使用 [档位生成入口](../contracts/testing.md#tressfx-物理交互入口) 创建派生资产。
逐帧采集的后台和文件格式见 [GPU 计时契约](../contracts/gpu-pass-timing.md#表格与滚动平均)。
例如从代码工作树运行：

```powershell
py -3 tool/hair/generate_rod_validation_scenes.py --resource-root ../VukanLearnResources `
    --variant capsules-animated --guide-counts 32
$env:VL_HAIR_FRAME_TIMINGS_CSV = (Join-Path $PWD 'artifacts/rod-raw-32.csv')
build/bin/main_editor.exe --initial-scene Generated/Validation/SC_rod_v3_capsules_animated_32.json `
    --frame-limit 60 --worker-thread-count 2 --no-dev-ui --exit-after-frames 420 `
    --perf-jsonl artifacts/rod-raw-32.jsonl
```

本机原始记录在 `artifacts/rod-sdf-guide-sweep-20261126-135713/`（不入库）。
