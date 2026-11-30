# Blob 分析样例

打开本目录的 `solution.json`，选择流程后按 F5。三个流程共用一张 40 × 30 的 Mono8 图，背景灰度为 220，三个矩形和一个噪点的灰度为 20。成功时，输出图像节点在 `results/` 写入带有质心、边界环的 PNG。

| 流程 | 输入与配置 | 候选 / 筛选后 / 输出 | 面积（px²） | 总面积 |
| --- | --- | --- | --- | --- |
| 灰度直接分析 | 单阈值，暗于 100，面积 5～100 | 4 / 3 / 3 | 30、20、12 | 62 |
| 二值化后分析 | 前序硬阈值 0～50，Blob 选择「不进行二值化」 | 4 / 3 / 3 | 30、20、12 | 62 |
| 截断后判定 | 同直接分析，最多输出 2 项 | 4 / 3 / 2 | 30、20 | 50 |

面积降序对应的质心为 (27.5, 17)、(14, 4.5)、(3.5, 4)。三个流程的数量判定都检查截断前是否恰好有 3 个目标，因此均为 OK。最后一个流程的 `truncated` 为 true。

在仓库根目录运行下列 PowerShell 命令。OpenCV Release DLL 目录需在 PATH 中。

```powershell
$cli = "./out/build/s67-gui/source/app/visionpro_cli.exe"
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
