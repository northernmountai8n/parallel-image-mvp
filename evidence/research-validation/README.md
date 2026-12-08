本目录保存 2026-12-08 最终源码上的真实回归数据：六套测试通过，三个恢复边界、真实错误像素和有界竞算均有原始证据。

# 研究增强与缺口修复验证记录

完整机制、审计修复、英文报告草稿、18页PPT提纲与演示流程见 [报告与PPT交接说明](../../docs/报告与PPT交接说明.md)。

## 版本与环境

- 基线提交：`08425361b931a2f7ffb51f554e953706df7e34a5`。增强版本见main最新提交和源码摘要，不能把基线哈希说成新功能已经存在的提交。
- WSL2 Ubuntu；Linux `6.6.87.2-microsoft-standard-WSL2`；g++ 13.3.0；Python 3.12.3。
- 实际使用 g++ 与六套 Python 入口。未安装 CMake，故本机没有本轮 CTest 执行结果；CMake 已注册同六套测试。
- 构建选项：`-std=c++17 -Wall -Wextra -Wpedantic -pthread`，cpp-httplib 作为 system include；构建无编译器警告。
- `source-manifest.sha256` 标识最终源码/测试/脚本；`binary.sha256` 标识被测二进制；`evidence-manifest.sha256` 用于核对 JSON、图表与日志。

## 自动化结果

| 入口 | 结果 | 关键内容 |
|---|---|---|
| smoke | PASS | 四PID、20块、1×1边角、串行正确性 |
| scheduling | PASS | 非抢占优先级、外部SIGKILL、重派去重 |
| storage | PASS | inode读写/目录/回收/重挂/ENOSPC |
| network | PASS | 独立会话、并发、权限、重启哈希、空间不足 |
| extensions | PASS | Halo、LRU、跨重启备份恢复、ID复用、真实三阶段存储强杀等 |
| research | PASS | 0/2/20块恢复、真实错误字节、竞算胜序/退出/取消、ETA、五策略实测指标复算 |

[verification.log](verification.log) 是一键入口捕获的完整六套输出。[补充日志](supplemental-verification.log) 是新增延时切换回归后，单独重跑research的真实输出。

## 原始数据索引

| 文件 | 内容与口径 |
|---|---|
| [recovery.json](recovery.json) | 实际SIGKILL，0/2/20块持久化边界；恢复后的状态、事件、重算数、串行匹配和fsck |
| [storage-crash.json](storage-crash.json) | 写块前/后、元数据发布前，独立进程强杀；三个阶段均无实验路径泄露，四个已有结果保持正确 |
| [semantic-comparison.json](semantic-comparison.json) | 同一个真实错误字节，检查关：1/49167字节不同；开：0/49167 |
| [semantic-violation.json](semantic-violation.json) | 实际错误结果拒收和重试的逐事件记录，含rule |
| [speculation-comparison.json](speculation-comparison.json) | 每种开关两轮、同图四块；受控+900ms慢任务，真实完成耗时和4/5次派发 |
| [race-backup_wins.json](race-backup_wins.json) | 备份先成功保存，原尝试晚到丢弃 |
| [race-original_wins.json](race-original_wins.json) | 备份也被加慢，原尝试先提交 |
| [race-original_exits.json](race-original_exits.json) | 原尝试实际退出，备份完成 |
| [race-backup_exits.json](race-backup_exits.json) | 备份实际退出，原尝试完成 |
| [race-cancel.json](race-cancel.json) | 竞算中删除作业，等待所有Worker空闲后的快照；不是持久事件全量跟踪 |
| [eta.json](eta.json) | 首次估计和样本数、完成实际与有符号误差；含服务累计研究计数 |
| [policy-benchmark.json](policy-benchmark.json) | 五策略各两轮，真实PID、计划/实际到达、首派发/完成和事件；四Worker、delay0、blur |

全块恢复实验是先构造“所有块已保存但meta仍running”的持久状态，再实际SIGKILL；不能说捕捉到了自然最后提交瞬间。零块实验覆盖已完整持久化提交的queued作业，不覆盖上传未完成时的一切崩溃。

## 可直接用于英文 PPT 的图表

| 文件 | 用途 |
|---|---|
| [五策略 PNG](figures/policy-comparison.png) / [SVG](figures/policy-comparison.svg) | 高优首次等待、普通周转、makespan；两轮均值 |
| [推测对照 PNG](figures/speculation-comparison.png) / [SVG](figures/speculation-comparison.svg) | 柱为两轮均值，点为各次样本；同时标明4/5次派发 |
| [policy.csv](figures/policy.csv) | 策略均值数据 |
| [speculation.csv](figures/speculation.csv) | 每次受控慢任务样本 |
| [recovery.csv](figures/recovery.csv) | 三个恢复边界数据 |

复建图表：

```bash
python3 scripts/plot_research.py evidence/research-validation evidence/research-validation/figures
```

需要可选 matplotlib。脚本不访问服务，不改变镜像；CSV由JSON直接提取，图表已实际打开检查文字和排版。

## 浏览器实操范围

已连接本次Linux后端，实际核对：管理员登录；慢块双PID竞算及落败丢弃；合法报文内错误像素的语义拒收、重排和0diff验证；零块SIGKILL恢复的真实JSON；五策略真实基准图表与来源标记。

最终Chrome验收已经接收并保存各类下载，PPM/PNG解码RGB相同；旧工具下载回执缺口已补齐。详细点击与文件证据见 [最终用户验收](../ui-validation/README.md)。

临时网页测试服务已关闭，临时浏览器标签页已关闭。没有为本轮创建永久后台任务。

## 结论边界

1. 存储是**进程崩溃**实验，`power_loss_test=false`；不代表真实设备掉电、撕裂写或写重排。
2. 五策略是计算/IPC实测，不含inode保存和在线像素参考；只有两轮，不能据此给出普适排名或尾延迟结论。
3. 推测实验用真实Worker的受控900ms等待，不是自然生产拖尾；额外工作计数不能换算成CPU/能耗节省。
4. ETA存在误差；来源为历史成本启发式，不提供SLA，也不能把样本多等同高精度。
5. 三项为PCS/T2C/LATE的课程适配，未实现完整论文系统；默认strict_priority、非抢占和磁盘格式保留。
6. 正式英文报告/PPT文件、小组真实贡献和最终答辩机器彩排仍需完成；本文交付的是详细说明、草稿、提纲和实测附件。
