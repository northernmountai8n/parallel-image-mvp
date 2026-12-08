本轮已补齐真实续跑和实验缺口，并实现 ETA/WFQ、在线语义检查、有界推测执行三项增强；六套 Linux 回归通过，原始数据随仓库保存。

# TileOS：报告与 PPT 交接说明

更新：2026-12-08。面向负责英文报告、PPT、答辩和现场演示的同学。本文含中文机制解读、英文报告正文草稿、逐页 PPT 提纲、演示步骤和证据索引；不等同于已经制作完成的正式英文报告文件或 PPT 文件。

## 1. 最终范围与汇报主线

汇报主线建议：**从“能并行处理图像”推进到“能解释调度、发现错误、应对慢任务，并用真实故障验证恢复”的操作系统课程系统。**

保留 Linux C++17、真实多进程、Socket IPC、自建 inode 文件系统、角色权限及真实可视化。课程默认模式仍是严格双优先级、同级 FIFO、图块非抢占。新策略作为管理员可选实验。

| 本轮新增 | 研究来源 | 解决的问题 | 页面可见证据 |
|---|---|---|---|
| ETA 与加权公平调度 | PCS，OSDI 2024 | 不只显示进度，还显示估计完成时间；比较响应、普通任务周转和公平份额 | 首次 ETA、当前 ETA、样本数、实际耗时、误差；五策略实测 |
| 在线语义检查 | T2C，OSDI 2025 | Worker 活着、报文合法，像素仍可能算错 | `semantic_violation → requeue → commit`，错误开关对照 |
| 慢图块有界推测执行 | LATE，OSDI 2008 | 进程没有退出但一个图块拖慢整个作业 | 同一图块两个真实 PID、不同 attempt、唯一胜者和落败丢弃 |

最终选择是“两项 2024/2025 思想 + 一项经典慢任务技术”。**未实施 F2FSJ、增量日志或磁盘格式改造，也未加入共享内存传输。** 这是控制改动范围后的最终方案。

术语统一：使用 **PCS-inspired / T2C-inspired / LATE-inspired**。我们实现的是适配课程规模的机制，不是完整复现三篇系统论文。

## 2. 审计发现与修复对照

此前审计基线为 `08425361b931a2f7ffb51f554e953706df7e34a5`。本次增强基于该基线；最终发布版本以 main 的提交与源码摘要为准。最终源文件摘要见证据目录。

### 2.1 真实缺口

| 原问题 | 原因/原行为 | 本轮处理 | 验证 |
|---|---|---|---|
| 首块提交前杀服务器，重启作业为 failed | 恢复入口只接纳 `running`，已持久化但尚未推进的 `queued` 被排除 | 同时恢复 `queued/running`，按已保存图块扫描缺失项 | 实际 SIGKILL：0/20、2/20、20/20 三边界均恢复 |
| 网页“崩溃/续跑”是动画 | 固定进度和示意恢复，不能证明磁盘恢复 | 替换为独立真实进程、专用镜像、精确停止点和 SIGKILL；显示后端 JSON | 网页实操及 `recovery.json` |
| 四策略图为固定 55ms 模型 | 图表有策略逻辑，但没有真实 Worker 运行耗时 | 移除后端模型，改为五策略各两轮真实多进程图像处理 | PID、派发/提交时间、原始到达记录、串行正确性 |
| 存储“三阶段断电”实际为异常注入 | 同进程抛异常不能代表进程强杀，更不能代表硬件掉电 | 独立进程到达写阶段后 SIGSTOP，监督者 SIGKILL，再挂载检查 | 三阶段 `actual_process_crash=true`、`power_loss_test=false` |
| “坏帧注入”只记模拟拒收事件 | 没有真的让 Worker 返回错误结果 | SIGUSR1 让真实 Worker 翻转一个结果字节；合法报文进入检查器 | 关检查漏出 1 字节；开检查拒收重算后 0 字节 |
| 新提交账本与备份恢复可能冲突 | 恢复旧快照后允许复用快照之后的 job ID | 新作业建立时清理同 ID 的旧提交账本，再载入有效预提交块 | 恢复后 ID 复用回归通过 |

零块恢复只覆盖**提交已完成持久化、但尚无图块提交**的情况。上传尚未完成、输入/描述未形成有效作业的任意中间崩溃，不在这条通过结论内。

“全部图块已保存但未标完成”的实验先正常生成所有块，再把完成标记回退为 running 并同步，然后真实强杀。这是有意构造的持久状态边界；不能写成恰好在自然执行的最后一条指令处断电。

### 2.2 课程要求与原有选做的现状

| 要求 | 本轮状态与证据 |
|---|---|
| Linux、C/C++ 核心、客户端—服务器 | WSL2 Ubuntu 编译运行；HTTP 接口和浏览器工作台 |
| 至少两个同时连接客户端、普通用户/管理员 | `network` 验证独立会话、并发上传、权限和越权拦截 |
| 至少四个真实 Worker、分块、优先级、非抢占 | `smoke/scheduling` 验证 PID、20 块、外部 SIGKILL、严格优先级及唯一提交 |
| 固定容量 inode 文件系统、多级目录、读写创建删除、分配回收 | `storage` 验证目录、跨块读写、复用、互斥挂载、ENOSPC 回滚 |
| 原图、描述、图块、成图经自建文件系统保存 | `/jobs/<id>/input.ppm`、描述/状态文件、`tiles/*.rgb`、`result.ppm`；HTTP 下载为客户端另存 |
| 正常重启读出完成作业、空间不足保持旧数据 | `network` 重启前后 SHA-256 相同，ENOSPC 后旧结果哈希不变 |
| Worker 退出检测、回收、补充、未提交块重入队、只计一次 | `scheduling/research` 验证真实退出、两种竞算胜序、任一尝试退出、取消 |
| 真实画布、队列/时间线、单块履历和最终正确性 | 页面使用后端状态/事件；研究演示、零块恢复和策略页已连接真实后端人工操作核对 |
| 邻域算法跨块一致性 | blur/sobel/sharpen/emboss 的 Halo 结果与整图串行逐字节相同 |
| LRU 缓存 | 已实现；`extensions` 验证同访问序列多容量结果 |
| 整盘备份恢复 | 已实现；跨重启清单、空闲恢复和结果核验通过；忙时拒绝覆盖 |
| 服务器异常退出续跑 | 本轮补齐零块边界；部分块和全块边界均通过 |
| 调度策略比较 | 五策略真实 Worker 实测，保留原始时间和正确性证据 |
| 英文报告与英文 PPT | 本文提供正文草稿和提纲；正式排版、组员信息与最终提交仍由小组完成 |

通过结论限于已运行的自动化案例及列出的页面操作；不意味着覆盖全部故障时序、任意负载或真实硬件断电。

## 3. 系统工作路径与关键约束

```mermaid
flowchart LR
    B[Browser clients] --> H[HTTP auth and role checks]
    H --> J[ServerJobs]
    J --> F[Fixed capacity inode image]
    J --> S[Scheduler and ETA]
    S --> W[Linux worker processes]
    W --> C[Result identity and pixel checks]
    C --> D[Save valid tile in inode image]
    D --> U[Unique commit and completion ledger]
    U --> E[Events and live visualization]
    E --> B
```

主服务管理调度与持久化，Worker 通过 `AF_UNIX/SOCK_SEQPACKET` 收发图块。普通图块最大 64×64；邻域算子从原图携带 Halo，返回核心块。浏览器只是上传、显示和控制入口，计算由 Linux Worker 完成。

一个逻辑图块由 `(job, tile)` 标识；一次执行由 `(job, tile, attempt, pid)` 标识。**执行可以重复，持久提交和完成计数必须唯一。** 此区别贯穿失败重试、推测执行、恢复扫描与可视化。

默认：`strict_priority`、4 个 Worker、像素检查开启、推测执行关闭、阈值 200ms、高优权重 3。研究配置仅当前进程有效，重启回到安全默认值。演示按钮会明确设置自己的配置。

## 4. 技术一：PCS 启发的 ETA 与 WFQ

### 4.1 思路与实际作用

PCS 讨论完成时间可预测性与性能、公平性的取舍，并使用 WFQ 和参数搜索寻找合适配置。我们借鉴“把估计完成时间作为可观察指标”和“给不同队列分配加权服务”的思路。[PCS 原文入口](https://www.usenix.org/conference/osdi24/presentation/bin-faisal)

本项目按算子累计真实执行观测，计算单位像素成本；使用待完成块数、当前优先级队列、Worker 数和串行保存平均耗时，给出剩余时间估计。没有历史样本时采用冷启动先验，界面显示先验或样本数。

当前估计是启发式：完整块成本乘剩余块数，并非精确模拟每个在跑图块的剩余计算。因此边角块、排队、主线程参考计算、延时调整、失败和后续到达都会带来误差。演示已有明显误差，不能宣传为高精度承诺。

首次估计在接纳作业时固定；当前 ETA 可以更新；完成后固定实际耗时和 `实际－首次估计`。这样不会在完成时把预测改成实际值来隐藏误差。暂停返回 `-1`，历史恢复作业缺少原始预测也返回无有效首次值。

### 4.2 WFQ 如何选块

只有高优和普通两个类，类内仍按 FIFO 取第一个可运行块。对队头块计算：

```text
高优候选虚拟完成值 = 高优虚拟完成值 + 估计块成本 / 高优权重
普通候选虚拟完成值 = 普通虚拟完成值 + 估计块成本 / 1
选择候选值较小的一类；只更新所选类的值。
只有一类可运行时，同步两个类的虚拟时间，避免空闲期积累不合理优势。
```

权重默认 3:1，可设高优权重 1–16。权重表达服务倾向，不保证短时间、任意尺寸图块下精确 75% 的 CPU 占用。配置热更新会重置虚拟时间。

**课程验收用默认 strict_priority。** WFQ 会允许普通任务在高优尚未清空时获得机会，因此它属于策略比较实验。所有策略均只决定下一块，已经运行的图块继续完成。

### 4.3 与论文的差别

没有 GPU 集群、训练任务抢占、自动参数搜索、Pareto 优化、SLA 保证和完整 PCS 实现。我们的 ETA 也只针对当前队列，字段为 `current_queue_no_future_arrivals`。不能把论文的精度/性能数字当成本项目结果。

## 5. 技术二：T2C 启发的在线语义检查

### 5.1 为什么合法 Socket 报文还不够

进程可能正常返回、头部和长度也合法，但像素错误。传统“进程退出再重试”捕捉不到这种静默错误。T2C 的核心方向是把测试里的语义知识用于运行期检查；论文通过静态、动态分析自动生成并推广检查器。[T2C 原文入口](https://www.usenix.org/conference/osdi25/presentation/lou)

本项目手工提炼检查规则，放到派发、接收、保存和计数边界。像素参考比较可开关，低成本身份/提交账本检查始终保留。

| 规则 | 检查位置 | 行为 |
|---|---|---|
| `worker_single_assignment` | 普通派发及备份派发 | 独立 PID 账本确认同一 Worker 同时仅一个任务 |
| `result_matches_dispatch` | 收到实际结果时 | 返回的 job/tile/attempt 必须与记录一致 |
| `pixel_matches_serial` | 有效结果保存前 | 首次按整图串行计算参考并缓存，提取核心块与真实结果比较 |
| `unique_durable_commit` | 成功保存后 | 独立 `(job,tile)` 集合不得重复插入 |
| `count_matches_durable_ledger` | 增加作业完成数前 | 读取已存块的长度，并核对调度提交集合与完成计数 |

像素不匹配会发出带 rule 的 `semantic_violation`，拒绝保存并重新排队。无其他活跃副本时才重排；每块失败预算为 3。其他内部账本不一致采用失败关闭，不能笼统说所有语义异常都会自动修好。

真实故障通过 SIGUSR1 触发：信号处理器只设置标志；Worker 正常计算后翻转一个输出字节，再通过正常 Socket 发回。错误确实跨过 IPC 接收路径，拒收事件由实际像素比较产生。

### 5.2 成本与边界

整图串行参考每作业缓存一次，额外占用一份图像内存和串行计算时间。`semantic_check_ms` 累计参考构建和核心块提取计时，不能直接当成严格的全部检查开销；端到端开关性能对照尚未系统测量。

我们的规则由人工编写，没有实现 T2C 的自动分析和检查器生成，也不能检测参考实现本身的共同错误、任意内存破坏或所有生产故障。独立整图路径主要用于发现分块、Halo、IPC 和错误返回等问题。

## 6. 技术三：LATE 启发的有界推测执行

### 6.1 触发条件

LATE 研究慢任务拖尾，并约束推测任务数量，避免过量副本争抢资源。我们借鉴“对慢任务启动有上限的备份，先完成有效结果者获胜”。[LATE 原文](https://static.usenix.org/events/osdi08/tech/full_papers/zaharia/zaharia_html/index.html)

同时满足下列条件才派发备份：

1. 管理员开启推测执行。
2. 高优和普通队列均没有可派发的原始任务；存在空闲 Worker。
3. 原尝试仍运行、非受控挂起、所属作业未暂停/取消、该块未提交也未推测过。
4. 已用时间达到 `max(配置阈值, 2 × 估计块成本)`。
5. 当前全局没有其他竞算组；候选中取已用时间最长者。

每块最多启动一次备份，全局最多一组竞算；竞算名额直到两个尝试均结束才释放。并发备份上限与每块失败预算分别维护，避免把备份误当失败次数。

### 6.2 谁赢、谁保存、谁计数

备份使用新 attempt 和真实空闲 PID，原进程继续运行。接收结果时先做身份/像素检查，然后同步保存；**第一个有效且成功保存的结果**提交。不是先发事件者，也不是先返回一个错误结果者获胜。

后到结果命中已提交位，记录 `duplicate_discarded`，不再次保存、不增加完成数。落败进程自然完成，不被抢占或强杀。一个尝试退出而另一份还活着时，先等待存活副本；没有活跃副本且未提交才重新排队。

取消作业会移除待派发状态，晚到结果丢弃。测试覆盖原尝试胜、备份胜、原尝试退出、备份退出与取消；四个逻辑图块始终只产生四次有效提交。

### 6.3 指标与局限

`speculative_dispatches` 记录备份派发数，`duplicates_discarded` 记录被丢弃的晚到结果数。`duplicate_work_ms` 是落败尝试从派发到接收的墙钟占用时间，包含等待；**不是 CPU 时间、指令数或能耗**。

演示慢任务由 SIGUSR2 让实际 Worker 在正常计算后额外等待 900ms。它是可复现的受控慢任务，不能称为生产负载随机拖尾。推测可能浪费计算，也可能在未来新任务到来时占用 Worker，因此默认关闭。

原论文按估计剩余时间和节点速度选择副本；我们没有任务内部进度或快节点排名，用已用时间/历史成本阈值简化。只能叫 LATE-inspired bounded speculation。

## 7. 真实恢复与存储实验怎样工作

### 7.1 作业恢复

提交先经自建文件系统保存输入、描述和 queued 状态。启动时扫描作业目录，接纳有效 queued/running 作业，读取已保存且尺寸有效的核心块，构造 committed 位图，再只派发缺失块。全块已保存时直接重建/确认完成结果。

网页实验通过 `posix_spawn` 启动同一可执行文件的 `--research-probe` 子进程，使用专用临时目录和镜像。子进程到达约定边界 SIGSTOP；监督者确认停止后发 SIGKILL，并用 waitpid 确认退出信号 9，再重新打开镜像续跑。

这样页面不会杀掉正在提供 HTTP 的主服务，但被测进程确实被内核强杀。原有 `extensions` 还保留真实 HTTP 服务在已有部分提交时被 SIGKILL、重新启动并完成下载的测试。

### 7.2 存储写阶段实验

先同步并复制当前镜像，在副本上启动独立进程；让其尝试创建实验目录和文件，在 `before_block_write`、`after_block_write`、`before_meta_publish` 精确停止后强杀。首次触发可能发生在创建目录的存储提交内，不能描述为已遍历任意大文件每一个覆盖写时序。

重挂后检查元数据槽、位图、可达性、孤立块、交叉引用、实验路径是否泄露，并将副本中已完成作业与串行结果比较。本次三阶段均保留原有效 generation，未暴露实验路径，已有四项结果正确。

磁盘仍使用原有写新块与双版本元数据发布机制；本轮只增加真实进程故障钩子，**没有改变磁盘布局**。SIGKILL 不会清空内核页缓存，也不制造设备撕裂写或写重排，因此标题统一为“process-crash consistency experiment”。

## 8. 实验口径、结果与复现

### 8.1 环境与六套验证

本轮环境：WSL2 Ubuntu，Linux `6.6.87.2-microsoft-standard-WSL2`，g++ 13.3.0，Python 3.12.3。环境没有 CMake，实际使用 g++ 严格警告选项和同六套 Python 入口；未声称本机已经执行过 CTest。CMake 已注册第六套测试，装有 CMake 的演示机应再跑一次。

| 测试入口 | 核验重点 | 结果 |
|---|---|---|
| `tests/smoke.py` | 四真实 PID、20 块、1×1 边角、输入校验、串行相等 | 通过 |
| `tests/scheduling.py` | 非抢占优先级、外部 SIGKILL、重派、唯一提交、灰度 | 通过 |
| `tests/storage.py` | inode、目录、读写、块复用、重挂、ENOSPC | 通过 |
| `tests/network.py` | 并发会话、权限、管理员恢复、重启哈希、空间不足 | 通过 |
| `tests/extensions.py` | Halo、LRU、跨重启备份恢复、真实存储强杀、五策略、配额和 ID 复用 | 通过 |
| `tests/research.py` | 三恢复边界、真实错误像素、竞算胜序/退出/取消、ETA、策略指标复算 | 通过 |

随后完成真实 Chrome 按钮验收，并修复延时成本污染、下载、角色缓存及验证徽标问题；最终六套后端回归通过，另单独复跑新增延时切换回归。详细点击证据见 [最终网页验收](最终网页按钮验收.md)。

### 8.2 本次数据

下表由证据目录原始 JSON 提取；未来重跑数值会变化。不要手工把数据改成更漂亮的结果，也不要把微型实验当成普适性能排名。

| 恢复边界 | 已保存/总块 | 重算块 | 恢复实验耗时 ms | 串行匹配 / fsck |
|---|---:|---:|---:|---|
| zero | 0/20 | 20 | 81.12 | true / true |
| partial | 2/20 | 18 | 66.68 | true / true |
| final | 20/20 | 0 | 37.76 | true / true |

| 推测开关 | 两轮完成耗时 ms | 每轮派发/逻辑块 |
|---|---|---|
| 关 | 1052.58 / 1054.63 | 4/4 |
| 开 | 778.64 / 693.23 | 5/4 |

| 策略 | 高优首次等待均值 ms | 普通周转均值 ms | makespan均值 ms |
|---|---:|---:|---:|
| fifo | 7.9 | 7.5 | 14.1 |
| strict_priority | 0.6 | 11.8 | 15.1 |
| aging | 1.4 | 13.2 | 16.2 |
| sjf | 0.1 | 12.8 | 15.4 |
| predictable_wfq | 1.2 | 11.6 | 14.3 |

静默错误对照：总计49167字节，关闭检查差异1字节；开启后0字节。ETA样例：首次1074.75ms、样本35，实际636.39ms，误差-438.36ms。此样例不能代替预测精度统计。

来源：[恢复](../evidence/research-validation/recovery.json)、[推测](../evidence/research-validation/speculation-comparison.json)、[策略](../evidence/research-validation/policy-benchmark.json)、[ETA](../evidence/research-validation/eta.json)。

五策略负载为四张确定性图像，宽分别 384/320/192/128、高均为 192，统一 blur；前两项普通、后两项高优，计划在 0/1/2/3ms 到达。实际接纳时间另记，指标以实际接纳为起点，不用计划时间代替已经发生的事件。

每策略新建真实 Worker 池，运行两轮，演示延时为 0。计时覆盖图像计算、IPC、调度与内存拼接；排除 Worker 池启动、镜像持久化和在线串行参考。串行参考在计时外生成，每轮全部结果必须匹配。这是计算/IPC 策略实验，不能标成“完整文件系统端到端吞吐”。

高优等待均值 = 高优作业 `first_dispatch_ms - admitted_ms` 的均值；普通周转均值 = 普通作业 `finish_ms - admitted_ms` 的均值；makespan 为本轮最后一个作业完成时刻，两轮再平均。原始事件可用于复算；时间戳导出保留一位小数，测试允许舍入误差。

推测对照两组各两轮，相同四块图像、四 Worker、140ms 演示延时、一个 Worker 额外等待 900ms，比较作业完成耗时与派发次数。不是 delay=0 的吞吐测试，也不能据此报告 p95/p99 或 CPU 节省。图表同时显示样本点和额外一次派发。

ETA 样例此前经历慢任务和配置变化，历史成本被污染、作业还经过暂停/恢复，所以误差不能解释成稳定负载精度。它证明首次预测被保留、完成误差可审计；后续应独立预热、隔离慢样本并增加重复实验，才能评价预测质量。

### 8.3 一键验证和运行

在仓库根目录执行 Linux 命令。可使用 WSL 内的 `/mnt/e/...` 路径；代码目录保留中文不会影响程序要求。

```bash
# 推荐：自动选择 CMake 或 g++，保留六套测试日志和源码 SHA-256
bash scripts/verify_linux.sh /absolute/path/to/build

# 若环境已经有 CMake，也可直接使用
cmake -S . -B build
cmake --build build -j 4
ctest --test-dir build --output-on-failure -V

# 创建新的演示镜像；不要对已有数据镜像重复执行初始化
./build/image_mvp --fs-init demo-dec08.img 16
./build/image_mvp --serve demo-dec08.img 8080 --delay-ms 250
```

访问 `http://127.0.0.1:8080/`。管理员 `admin/admin-demo`，普通账号 `alice/alice-demo`、`bob/bob-demo`。若验证时指定别的构建目录，后两条的可执行文件路径相应替换。

`scripts/plot_research.py` 根据归档 JSON 重建英文 PNG/SVG 图和 CSV，需要可选的 matplotlib；运行时指定输出目录，不影响服务或磁盘镜像。

## 9. 现场演示流程：建议 7–9 分钟

先完成一次本机六套测试，使用新演示镜像，浏览器打开真实后端地址，登录管理员。页面必须处于在线模式；直接打开 HTML 的离线预览中存在示例数据，不能当实验成功证明。

| 时间 | 操作 | 讲解重点 | 应拍摄/保留的证据 |
|---|---|---|---|
| 0:00–1:00 | 画布/调度页，设 4 Worker、strict_priority、250–600ms 延时；触发普通+高优演示 | 队列可变，已在跑块不抢占；高优影响下一次派发 | 四个真实 PID、双队列、高优到达线 |
| 1:00–2:00 | 选忙 Worker 强杀或运行原有自动演示；查看重派和单块履历 | 进程退出恢复与慢进程推测不同 | `worker_exit → requeue → dispatch → commit`；最终 verify |
| 2:00–3:20 | 调度页研究卡片点击“双 PID 慢块竞算” | 按钮设置四 Worker、250ms、strict_priority、像素检查开、推测开、阈值80ms；真实 SIGUSR2 加慢 | 同 job/tile 的 A1/A2 在两个 PID 重叠；一条 commit，一条 duplicate_discarded |
| 3:20–4:20 | 等落败进程自然结束，再点“真实错误像素检测” | 此按钮关闭推测、保持检查；SIGUSR1 翻转真实输出 | `semantic_violation` 的 rule；attempt递增；四块只提交四次；verify 0 diff |
| 4:20–5:30 | “容错注入与续跑”中选零块实验，再依次部分/全块边界 | 专用镜像、真实进程 SIGKILL；HTTP主服务继续提供页面 | `signal=9`、`before_committed`、`recomputed`、`serial_match`、`fsck.ok` |
| 5:30–6:40 | 策略与性能基准页，刷新实测；调度策略可选 WFQ | 五策略同负载；解释高优等待与普通周转取舍；返回默认策略再做必做验收 | `source=real_linux_workers`、delay0、两轮、编译器和真实图表 |
| 6:40–7:40 | 画布看首次 ETA/实际/误差；容错页运行一个存储写阶段强杀 | 展示预测可审计；存储实验是进程崩溃而非硬件掉电 | ETA样本数与有符号误差；存储 JSON 的两个 crash/power 标志 |
| 7:40–9:00 | 导出研究证据；备份/LRU按时间补充；退出演示回到默认配置 | 用原始事件支撑结论 | JSON、逐字节验证、备份恢复和 LRU 页面 |

新三项功能由研究卡片单独演示，原有快捷键 A 的自动流程只覆盖原来的优先级/强杀/履历/校验，不会自动串起全部研究功能。不要边运行自动流程边点击研究按钮。

完成作业后落败副本可能仍在自然运行，先等 Worker 全部空闲再点下一实验或恢复备份。真实性能基准使用 delay0；受控竞算演示使用延时便于观察，两者数值不可混用。

研究卡片有“导出研究证据”按钮，代码将当前状态与事件生成 JSON。最后的 Chrome 用户流程测试已接收并保存研究JSON、策略JSON、事件JSON、加速比JSON、PPM与PNG，下载回执已补齐；PPM与PNG的RGB逐字节相同。归档原始实验JSON也可直接引用。

## 10. 给 PPT 同学的逐页英文提纲

建议 16–18 页，投影正文用英文。每页只放 2–4 个短点，细节放英文备注或口头解释。以下中文是讲解提示，不直接作为英文提交页正文。

| 页 | English title & slide text | 中文讲解 / 配图证据 |
|---|---|---|
| 1 | **TileOS: Observable Parallel Image Processing** — Linux processes; durable tiles; auditable recovery | 写真实组员、班级、日期；不要虚构贡献分工 |
| 2 | **Requirements and Scope** — Client–server; four workers; priority queues; inode image; live evidence | 摘要映射必做/四选做；报告与PPT英文 |
| 3 | **Architecture** — Browser → authenticated server → scheduler → workers → checked durable commit | 使用第3节架构图，强调主服务与Worker分工 |
| 4 | **Tiled Processing and Halo** — 64×64 cores; original-image neighbors; byte-exact serial validation | 放Halo边界对比和verify；blur只是已实现算法，不称课程强制算法 |
| 5 | **Non-preemptive Scheduling** — Strict priority by default; FIFO within a class; running tiles continue | 放真实队列+甘特；说明高优不打断当前块 |
| 6 | **A Small Inode File System** — Fixed capacity; directories; allocation/reclamation; durable publication | 放inode树/位图和ENOSPC旧结果哈希，说明未改格式 |
| 7 | **Audit Findings** — Zero-commit recovery gap; modeled policy chart; simulated crash UI | 用before→after三行表；不把旧动画当现证据 |
| 8 | **Recovery at Three Boundaries** — 0/20, 2/20, 20/20 saved; recompute only missing tiles | 用recovery数据；全块边界为构造状态后强杀 |
| 9 | **Real Policy Experiments** — Five policies; two repetitions; real Linux PIDs; delay=0 | 放policy图；页脚写compute/IPC、无镜像保存/在线参考 |
| 10 | **PCS-inspired ETA and WFQ (OSDI 2024)** — Measured cost; class weights; first estimate and final error | 放公式和ETA字段；不宣称完整PCS或高精度 |
| 11 | **T2C-inspired Semantic Checks (OSDI 2025)** — Identity ledger; serial pixel oracle; unique durable commit | 放合法错误像素路径；人工规则，不是自动生成框架 |
| 12 | **Silent Corruption: A Controlled Comparison** — Checks off: 1 differing byte; checks on: reject, retry, 0 differences | 放semantic-comparison与violation；说明只注入一个错误字节 |
| 13 | **LATE-inspired Bounded Speculation (OSDI 2008)** — One backup; idle worker; original continues; first valid durable result wins | 放两个PID同块竞算示意与真实时间线，注明每块/全局上限 |
| 14 | **Latency versus Extra Work** — Controlled +900ms delay; two samples per mode; 4 versus 5 dispatches | 放speculation图；不是生产p99，墙钟占用不是CPU耗时 |
| 15 | **Race and Failure Cases** — Either attempt may win or exit; cancellation; exactly one logical commit | 四case用原始trace，cancel显示无忙Worker；执行可重复，提交不重复 |
| 16 | **Process-crash Consistency** — Real SIGKILL at three write stages; remount; fsck; existing results preserved | 放storage-crash；明确not a device power-loss test |
| 17 | **Validation and Limitations** — Six suites passed; serial equality; reproducible events; small workload limits | 放PASS日志与证据目录；留一行clean Linux/CTest复跑待做 |
| 18 | **References and Contributions** — PCS 2024; T2C 2025; LATE 2008; course-scale adaptations | 放下方正式引用；实际组员分工自行核实填写 |

图表文件与 CSV 在 [研究证据目录](../evidence/research-validation/README.md)。柱形和样本点可以直接放进英文 PPT；标题、单位、负载限制和 n=2 页脚应保留。

## 11. 英文报告正文草稿

以下可作为报告主体起稿，图表和数值表使用第8节归档数据。封面、课程模板、组员贡献、目录和页码由小组补齐；不要把本轮未执行的 clean-machine CTest 写成已通过。

### Abstract

TileOS is a Linux client–server system for parallel image processing and operating-system experiments. A C++ server partitions images into tiles, schedules real worker processes through Unix-domain sockets, and stores inputs, metadata, completed tiles, and final images in a fixed-capacity inode-based disk image. The default scheduler provides non-preemptive strict priority with FIFO ordering within each priority class. Live views expose the image canvas, queues, process timelines, and individual tile histories.

This revision repairs a zero-commit recovery gap and replaces modeled or animated demonstrations with measured worker execution and isolated process-crash experiments. It also introduces three course-scale research adaptations: completion-time estimation with weighted fair scheduling, online semantic checks, and bounded speculative execution. Six integration suites pass in a WSL2 Linux environment. Evaluation includes serial byte equality, real SIGKILL recovery, controlled silent corruption, and both outcomes of duplicate execution. The experiments establish the tested mechanisms rather than general performance guarantees.

### 1. System Design and Required Functionality

The browser authenticates users and submits image jobs to the C++ HTTP server. Ordinary users access their own jobs, while administrators inspect global state and configure experiments. The server divides an image into cores of at most 64×64 pixels. Neighborhood-dependent operators receive halo pixels from the original image, preventing tile boundaries from changing the algorithm's output. Workers return core pixels through message-oriented Unix-domain sockets.

The server records each logical tile using a job and tile identifier. An execution attempt additionally carries an attempt identifier and a worker PID. Failed or speculative execution may therefore produce several attempts for one logical tile. Completion is defined by a valid durable tile commit, not by the number of returned messages. A serial whole-image implementation provides an independent processing path for validation.

All job artifacts pass through the custom file system. The fixed-capacity image contains inode metadata, directory entries, allocation state, and data blocks. Existing publication uses new block allocation and versioned metadata slots. This revision preserves the disk format. Storage tests cover nested paths, block reuse, remounting, and failure under insufficient space; network tests also verify that completed downloads survive restart without changing their SHA-256 hashes.

### 2. Recovery and Fault Experiments

The previous recovery path recognized running jobs but excluded fully persisted jobs still marked queued. Consequently, a crash before the first tile commit could turn a valid submitted job into a failed job after restart. The revised loader accepts both states, scans valid saved tile cores, and schedules only missing tiles. It also handles a state in which all tile files exist while the job completion marker is still pending.

The recovery experiment launches a separate process against a dedicated disk image. A stopping barrier identifies the intended boundary, and a supervisor delivers SIGKILL and verifies the termination signal. The image is then reopened, missing work is recomputed, and the final output is compared with serial processing. Tested saved-tile counts are zero, two, and twenty out of twenty. The last case constructs the desired persistent state before the actual process kill.

Storage experiments use a synchronized copy and real process termination at three write stages. Remounting checks allocation consistency, namespace visibility, and preservation of existing results. These are process-crash experiments: they do not clear kernel caches, emulate torn device writes, or establish correctness under arbitrary hardware power failure.

### 3. Completion-time Estimation and Weighted Scheduling

Inspired by PCS [1], TileOS exposes completion-time estimates and an experimental weighted fair policy. The cost model aggregates observed time per pixel for each operator and includes an estimate of serial saving time. Queue precedence, outstanding tile count, and worker count contribute to the remaining-time estimate. A cold-start prior is explicitly identified when observations are unavailable.

The first estimate is retained at admission. A separate current estimate may change, and completion records actual elapsed time and its signed difference from the original estimate. Paused jobs report an unavailable remaining estimate. The model assumes the current queue and does not predict future arrivals. It approximates remaining work rather than precisely modeling every running tile, so delays, failures, workload changes, and boundary tiles can reduce accuracy.

The experimental policy assigns weights to high and normal classes and chooses the queue head with the smaller candidate virtual finish value. FIFO ordering is preserved within each class, and dispatched tiles are never preempted. The default remains strict priority for course validation. This implementation does not include PCS's cluster environment, automated configuration search, or predictability guarantees.

### 4. Online Semantic Checks

Inspired by T2C [2], the system moves selected correctness properties into the running commit path. The rules are manually implemented rather than automatically derived. Independent records check worker assignment identity, result identity, unique logical commits, and consistency between durable tiles and completion counts. Optional pixel checks build and cache a serial whole-image reference, then compare each returned core before saving it.

A controlled fault changes one byte inside a worker's otherwise valid result packet. Without pixel checks, the completed image contains one differing byte. With checks enabled, the server reports a semantic violation, rejects the result, retries the tile, and completes with zero differences. This demonstrates detection of the injected silent error. It does not establish detection of all possible semantic faults or errors shared by both processing implementations.

The reference path requires extra memory and serial computation. Pixel-check counters and partial timing instrumentation are exposed, but a systematic end-to-end overhead study remains future evaluation. Internal ledger violations fail closed; only the demonstrated pixel mismatch follows the local retry path.

### 5. Bounded Speculative Execution

Inspired by LATE [3], TileOS distinguishes a live but slow attempt from a terminated worker. When original ready work has drained and a worker is idle, an enabled speculation policy may launch a second attempt for a sufficiently slow tile. The implementation uses elapsed time and observed tile cost, permits at most one global race, and speculates each tile at most once. It does not implement internal progress reporting or fast-node selection from the original work.

The original attempt continues. The first valid result that is successfully saved commits the logical tile. A later result is discarded without another save or completion increment. The loser finishes naturally, retaining non-preemptive behavior. If either attempt exits, a surviving copy can still complete the tile; retries occur only when no live copy remains. Tests exercise both winner orders, either process exiting, and cancellation.

The demonstration adds 900ms of controlled waiting to one real worker. Two repetitions per mode compare job completion latency and dispatch count. Enabling speculation uses five attempts for four logical tiles in this workload. The latency observations describe this controlled case, not production tail percentiles. Reported loser occupancy is wall-clock time, not measured CPU work.

### 6. Evaluation and Limitations

The evaluation environment uses WSL2 Linux, g++ 13.3.0, and Python 3.12.3. A warning-enabled build and six Python integration suites pass. CMake registers the same suites, but CTest was not executed in this environment because CMake was unavailable. The archived verification log and source hashes identify the tested local source state.

The policy experiment runs five policies with real workers, two repetitions, identical generated images, and zero demonstration delay. It records planned arrivals, actual admission times, dispatches, commits, and serial equality. High-priority waiting time begins at actual admission; normal turnaround ends at the final tile commit. Timed work covers scheduling, image computation, IPC, and in-memory assembly, excluding persistent storage and the online serial oracle. The data therefore supports an auditable policy comparison within this workload, not a universal ranking or complete-system throughput claim.

The system's main engineering result is a consistent connection between observed events, validated pixels, durable state, and completion counts. Remaining limitations include small samples, a heuristic ETA model, controlled rather than naturally occurring stragglers, reference-computation cost, and incomplete hardware-failure coverage. Final presentation preparation should include a clean-machine rehearsal, browser download confirmation, and the required English report and slides.

## 12. 答辩常见问题与准确说法

| 提问 | 建议回答 |
|---|---|
| 这还是操作系统大作业吗？ | 图像只是工作负载；核心展示真实进程、IPC、调度、权限、inode存储、故障恢复和状态观察。 |
| 怎么证明是四个真实进程？ | 页面PID与/proc遥测、测试PID记录、外部kill后的退出和补充PID；不是四个前端计时器。 |
| 高优任务为什么没立即打断普通块？ | 必做要求非抢占；运行中的块继续，高优影响后续派发。 |
| WFQ与严格优先级矛盾吗？ | WFQ是明确切换的比较策略；必做验收和默认模式用strict_priority。 |
| 两份算同一块会不会算两次完成？ | attempt允许重复；有效保存后由位图和独立提交集合只计一次，晚到结果丢弃。 |
| 为什么不立刻杀掉落败进程？ | 保持非抢占、简化状态与资源处理；代价是落败尝试继续占用进程，指标明确记录墙钟占用。 |
| 错误结果先返回会赢吗？ | 不会。先经过身份/像素校验，再成功保存才能提交；先返回的错误结果只会拒收。 |
| 为什么三个恢复实验不把网页一起杀掉？ | 专用独立进程确实SIGKILL，避免HTTP控制面消失；原有自动化测试还覆盖主HTTP服务强杀重启。 |
| 三阶段是真断电吗？ | 是真实进程强杀，未清内核缓存、未模拟硬盘撕裂写，不能宣称物理断电。 |
| T2C是不是自动生成检查器？ | 原论文是；本项目手工提炼并在线执行规则，所以名称加inspired。 |
| 做串行参考会不会抵消并行收益？ | 有这个成本，默认用于课程正确性展示；真实策略计时关闭在线参考，保留计时外校验，分别报告范围。 |
| ETA为什么有误差？ | 模型是历史成本和当前队列近似，不预测未来到达；慢样本、暂停、边角块和配置变化都会影响，报告保留首次估计和误差。 |
| 论文里的加速数字能引用成本项目结果吗？ | 不能；论文结果属于原论文，我们只引用方法，本项目只引用随仓库保存的实测。 |
| 是否实现了增量journal/F2FSJ？ | 没有。为减少存储风险保留已有格式，只增加故障测试钩子。 |
| 备份恢复后job ID重复怎么办？ | 空闲时恢复旧快照可能合法复用后续ID；本轮重置同ID提交账本并做了回归。 |

### 12.1 可以写与不能写

可以写：六套回归通过；三个明确恢复边界通过；受控1字节静默错误被检测；双PID竞算只有一个逻辑提交；五策略有真实时间/PID/正确性证据；两项2024/2025思想加一项经典技术的课程适配。

不要写：完整复现PCS/T2C/LATE；生产级分布式平台；真实硬件掉电全部通过；推测普遍加速某个百分比；CPU开销仅为某值；高精度ETA/SLA保证；自动生成语义检查器；本轮已经生成正式英文PPT。

### 12.2 代码、接口与原始证据索引

| 入口 | 定位内容 |
|---|---|
| `src/research_scheduler.cpp` | ETA成本/范围、WFQ研究配置、有界推测触发、真实五策略实验 |
| `src/scheduler.cpp/.hpp` | 普通派发、WFQ选块、接收校验、唯一提交、进程退出重试与取消 |
| `src/server_jobs.cpp/.hpp` | queued/running恢复、存储计数检查、ETA首次/实际字段、实验JSON |
| `src/worker_pool.cpp` | 实际Worker循环、SIGUSR1错误字节、SIGUSR2额外等待 |
| `src/research_labs.cpp/.hpp` | 专用镜像、posix_spawn、停止屏障、SIGKILL和恢复 |
| `src/inode_fs.cpp/.hpp` | 保留原格式，新增写阶段进程停止钩子 |
| `src/http_server.cpp` | 管理员鉴权、研究配置、慢/错故障、恢复实验接口 |
| `web/index.html` | 研究卡、ETA、双PID甘特、单块rule、真实恢复/策略显示与导出 |
| `tests/research.py` / `tests/extensions.py` | 新机制与真实故障的可复现测试，原始JSON写入 |
| `scripts/verify_linux.sh` | 构建、六套测试、验证日志、源文件摘要 |

| HTTP接口/字段 | 使用方式 |
|---|---|
| `POST /api/admin/research` | 表单必须含`semantic_checks=0|1`、`speculation=0|1`；`threshold_ms=20..5000`、`high_weight=1..16`可选，省略分别使用200/3 |
| `POST /api/admin/config` | 可设`policy=predictable_wfq`；恢复验收默认用`policy=strict_priority` |
| `POST /api/admin/fault` | `kind=slow|corrupt|hang`，附`pid/job/tile/attempt`，服务端核验仍匹配当前尝试 |
| `POST /api/admin/recovery-demo` | `phase=zero|partial|final` |
| `GET /api/admin/state` | `research`为当前服务累计计数，不是某个单作业的CPU性能报告 |
| `GET /api/jobs/{id}` | `eta_initial_ms`、`eta_initial_samples`、`eta_remaining_ms`、`elapsed_ms`、`eta_error_ms`、`prediction_scope` |
| `GET /api/admin/policy-bench` | 五策略、两轮、真实PID和逐事件时间，scope说明计时范围 |
| `POST /api/admin/fs/crash-test` | `stage=before_block_write|after_block_write|before_meta_publish` |

组员分工表建议留“姓名、本人负责模块、代码/文档证据、测试/演示职责”四列，按真实工作填写。不要从提交数或本次自动化工作臆造每个人贡献。

## 13. 正式参考文献

1. Abdullah Bin Faisal et al. **When will my ML Job finish? Toward providing Completion Time Estimates through Predictability-Centric Scheduling.** OSDI 2024, pp. 487–505. [USENIX页面](https://www.usenix.org/conference/osdi24/presentation/bin-faisal) · [PDF](https://www.usenix.org/system/files/osdi24-bin-faisal.pdf)。本项目借鉴ETA目标和WFQ取舍，不复现搜索框架。
2. Chang Lou et al. **Deriving Semantic Checkers from Tests to Detect Silent Failures in Production Distributed Systems.** OSDI 2025, pp. 19–38. [USENIX页面](https://www.usenix.org/conference/osdi25/presentation/lou) · [PDF](https://www.usenix.org/system/files/osdi25-lou.pdf)。本项目借鉴测试语义进入运行期，检查器为人工实现。
3. Matei Zaharia et al. **Improving MapReduce Performance in Heterogeneous Environments.** OSDI 2008. [USENIX原文](https://static.usenix.org/events/osdi08/tech/full_papers/zaharia/zaharia_html/index.html)。本项目借鉴有上限的慢任务备份，不复现完整进度/节点速度估计。

课程条款依据是用户提供的课程指引PDF；论文仅为增强设计的参考，不构成老师新增的必做要求。早期审计和逐句课程解读保留在仓库上级目录，当前功能结论以本文及随仓库保存的最终证据为准。
