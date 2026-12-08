# 真实 Chrome 最终用户验收

2026-12-08，真实Chrome+WSL2 Linux服务，1440×1000，专用64MiB镜像。完整测试退出码0。

- 实际点击 204 次，61 项状态/下载检查通过。
- HTML中全部 107 种静态按钮动作均已实际点击，无遗漏。相同onclick的重复按钮按主要页面入口验证；动态PID/作业/备份入口也已点击。
- 页面脚本错误0；另有原有browser_regression的history/late/png/admin四项通过、Linux六套回归通过。
- PPM和PNG真实下载落盘，解码RGB逐字节相同；研究/事件/策略/加速比JSON均取得下载回执。
- 完整自动演示正常结束，并测试暂停、继续、下一步、停止与注销。

[完整说明](../../docs/最终网页按钮验收.md) · [状态及点击/HTTP记录](results.json) · [覆盖清单](coverage.json) · [连续运行日志](run.log) · [工作台截图](scheduler.png) · [注销后截图](last-page.png)

下载文件：[PPM](result.ppm)、[PNG](result.png)、[研究](research.json)、[事件](events.json)、[策略](policies.json)、[加速比](speedup.json)。后端数据与计时范围见 [研究验证](../research-validation/README.md)。

本轮修复：延时成本污染导致竞算不触发；在线ENOSPC伪成功；角色缓存残留；PPM下载不稳定；跨作业验证徽标和空画布旧信息。细节及复现入口见完整说明。

原始HTTP记录只含URL和状态，没有保存Cookie、令牌或密码。401错误密码和400无效阈值为有意负向测试。未穷举所有浏览器、移动端、连续双击和断网时序，不把一次验收当作不存在任何bug的保证。
