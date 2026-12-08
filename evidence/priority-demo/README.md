# 优先级演示与存储验收

历史记录：本目录保留原阶段结果。2026-12-08 已用真实 Worker 替换策略模型，并补齐恢复边界与研究增强；当前结果见 [本轮验证](../research-validation/README.md)，原始历史数据不改写。

基线为 `46298a3`。本目录的记录对应收录这些文件的优化提交。README、TODO 及下方英文报告段落均可通过同一版本查看。

| 检查 | 实际结果 | 证据 |
|---|---|---|
| P 两步演示 | 高优作业入队时，4 个 PID 正在执行同一普通作业，另有 16 块待派发。下一次派发选中高优块。 | [真实事件摘要](priority-proof.log) |
| A 自动导览的优先级环节 | 再次观测到 4 个忙 PID 和 16 个待派普通块；下一次派发也属于高优作业。 | 同上 |
| 超时保护 | 测试控制状态接口持续返回空闲进程；只提交了普通作业，高优作业未提交。 | 同上最后一行 |
| 重启导出 | 在同一镜像正常重启后下载，整份 PPM 与重启前逐字节相等。 | [CTest 的 RESTART 行](fixed-ctest.log) |
| 镜像写满 | 新作业失败，下载返回 409；旧作业仍可读且与写满前逐字节相等。 | [CTest 的 ENOSPC 行](fixed-ctest.log) |
| 浏览器和故障恢复 | 三个独立 Chrome 会话；管理员与终端各终止一个忙 worker；每份作业 20 个唯一提交；PNG 的 RGB 差异为零。 | [事件记录](result.json)、[Linux 工作台](linux-scheduler.png)、[单块履历](tile-history.png) |

基线和优化版在 WSL2 上的五组 CTest 均通过，原有四项 Chrome 回归也均通过。新浏览器测试检查 P、A 的**插队环节**和负向条件；它没有逐步验收 A 导览的每个后续按钮。策略图中的时间为模型估算，正式性能分析仍需用同批图像关闭延时另行测量。

## 复现步骤

从仓库根目录构建并运行 CTest。选择新的测试镜像文件，在独立终端启动服务。

```sh
cmake -S . -B build && cmake --build build -j
(cd build && ctest --output-on-failure -V)
./build/image_mvp --fs-init demo-check.img 64
./build/image_mvp --serve demo-check.img 8080 --delay-ms 600
```

安装 Playwright、Chromium 和 Pillow 后，用另一终端对空闲的专用测试服务运行：

```sh
python tests/browser_regression.py
TILEOS_URL=http://127.0.0.1:8080 python tests/priority_demo_browser.py
```

## English report excerpt

The priority demo reads the scheduler state before submitting the high-priority job. In both tested entry points, four workers were executing tiles from the same normal-priority job and 16 normal tiles remained queued. The next dispatch selected a high-priority tile. A separate test held the observed state below saturation and confirmed that the demo did not submit the high-priority job. For storage, we compared downloaded PPM files before and after a server restart and before and after a new job exhausted the disk image. Both comparisons returned identical bytes; the test log includes the SHA-256 digests.
