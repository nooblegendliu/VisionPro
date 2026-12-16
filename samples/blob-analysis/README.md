# Blob 分析样例

使用启用 OpenCV 的构建。在桌面打开本目录的 `solution.json`，选择流程后按 F5。三个流程共用一张 40 × 30 的 Mono8 图，背景灰度为 220，三个矩形和一个噪点的灰度为 20。成功时，输出图像节点会在方案目录下的 `results/` 写入带有质心、边界环的 PNG。可在方案副本中运行并检查产物。

| 流程 | 输入与配置 | 候选 / 筛选后 / 输出 | 面积（px²） | 总面积 |
| --- | --- | --- | --- | --- |
| 灰度直接分析 | 单阈值，暗于 100，面积 5～100 | 4 / 3 / 3 | 30、20、12 | 62 |
| 二值化后分析 | 前序硬阈值 0～50，Blob 选择「不进行二值化」 | 4 / 3 / 3 | 30、20、12 | 62 |
| 截断后判定 | 同直接分析，最多输出 2 项 | 4 / 3 / 2 | 30、20 | 50 |

面积降序对应的质心为 (27.5, 17)、(14, 4.5)、(3.5, 4)。三个流程的数量判定都检查截断前是否恰好有 3 个目标，因此均为 OK。最后一个流程的 `truncated` 为 true。

配置 OpenCV 运行库后，在仓库根目录执行。命令中的构建目录按本机配置替换。[构建与运行环境](../../docs/development.md)

```powershell
$cli = "./out/build/desktop-release/source/app/visionpro_cli.exe"
$solution = "./samples/blob-analysis/solution.json"
foreach ($flow in "fe79057a-0626-47d8-a24a-000000000100",
                  "fe79057a-0626-47d8-a24a-000000000200",
                  "fe79057a-0626-47d8-a24a-000000000300") {
    $json = & $cli run --solution $solution --workflow $flow
    if ($LASTEXITCODE -ne 0) { throw "流程执行失败 $flow" }
    $blob = ($json | ConvertFrom-Json).nodes | Where-Object { $_.id.EndsWith("03") }
    $blob.outputs | Where-Object { $_.id -in "candidate_count","eligible_count","count","total_area","judgement_text" } |
        Select-Object id,value
}
```

[Blob 分析契约](../../docs/design/blob-analysis-node.md) · [测试入口](../../tests/README.md)
