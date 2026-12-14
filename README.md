# TileOS — 并行图像处理与故障恢复系统

[报告与 PPT 完整交接说明](docs/报告与PPT交接说明.md) · [本轮真实验证证据](evidence/research-validation/README.md) · [早期演示与存储记录](evidence/priority-demo/README.md) · [小组工作清单](TODO.md)

最终用户流程与按钮验收见 [网页按钮验收](docs/最终网页按钮验收.md)。真实 Chrome 测试入口为 `tests/full_ui.py`，需要专用空闲 Linux 服务、Playwright、Pillow 和 Chrome；通过 `TILEOS_URL`、`BROWSER_EXE`、`UI_OUTPUT` 指定地址、浏览器与证据目录。

本项目面向《操作系统实训》课程设计，基于 **Linux C++17**（`posix_spawn` 真实多进程 + `AF_UNIX SOCK_SEQPACKET` IPC + 自建 Inode 固定容量磁盘镜像 + `cpp-httplib` 服务端）与 **零依赖单文件交互式 HTML 前端**（`web/index.html`）实现。

项目实现课程核心功能与 4 项官方选做拓展，并提供 Halo 邻域处理、真实故障实验、动态进程池、运行期作业控制及 Linux `/proc/<pid>` 遥测。本轮补齐续跑边界与真实策略实验，新增 ETA/WFQ、在线语义检查、有界推测执行；核验范围、数据和限制见顶部交接说明。

---

## 一、功能全景对照表（必做 vs 官方拓展 vs 额外创新）

### 1. 课程必做核心功能（对齐《课程指引》§2.1–§2.5）

| 模块 | 实现内容 | 关键代码 |
|---|---|---|
| **Client-Server 与角色权限 (§2.1)** | 预置 `alice / alice-demo`、`bob / bob-demo`（普通用户，严格作业隔离）与 `admin / admin-demo`（管理员全局视角），支持多客户端并发登录、Cookie 会话鉴权与越权拦截（HTTP 401/403/404） | `src/http_server.cpp` |
| **并行分块处理与非抢占调度 (§2.2)** | 将图像按最大 `64×64` 划分为矩形图块（含非对齐 `1×1` 边角块），由真实 Linux Worker 进程通过 Unix 域套接字并行处理并按坐标拼接；支持普通/高优先级双队列非抢占调度（同级 FIFO，已派发图块不被打断） | `src/scheduler.cpp`, `src/worker_pool.cpp`, `src/image.cpp` |
| **自建 Inode 简化文件系统 (§2.3)** | 固定容量镜像文件，含超级块、双版本校验元数据槽（位图 + 8192 Inode）、4096B 数据块链、多级目录解析与目录安全保留区；写前分配新块 + `fsync` 原子发布元数据，支持重启重挂与 `ENOSPC` 安全回滚 | `src/inode_fs.cpp`, `src/disk_commands.cpp` |
| **故障检测与接力恢复 (§2.4)** | 支持管理员网页终止（校验 `pid/job/tile/attempt` 一致性）及终端外部 `kill -9 <pid>`；`waitpid` 回收退出进程、补起新 PID、未提交图块按原优先级递增尝试号重入队、提交去重确保唯一计入 | `src/scheduler.cpp`, `src/worker_pool.cpp` |
| **三大必做可视化 (§2.5)** | ① **图块画布**：实时区分等待/运行(PID)/完成(真实处理后 RGB 像素)/故障重试(`↻`)；② **队列与 PID 时间线**：双就绪队列 + 多 PID 并行甘特图（含高优到达线与 SIGKILL 退场标记）；③ **单块执行履历**：点击任意图块滑出抽屉追溯完整 `dispatch → worker_exit → requeue → dispatch → commit` 链 | `web/index.html` |

---

### 2. 课程指引官方拓展功能（§2.6，4/4 全覆盖）

| 官方拓展项 | 实现方式与验收亮点 | 对应接口 / 文件 |
|---|---|---|
| **① 可配置容量 LRU 块缓存** | 在 `inode_fs::ImageDisk` 内实现 O(1) 哈希表 + 双向链表 4KB 块缓存，支持运行时动态修改容量（`16/32/64/128/256` 块），统计命中/未命中/淘汰次数，并提供**同一块访问序列下 5 档容量的命中率曲线对比** | `src/inode_fs.cpp`, `POST /api/admin/fs/lru-bench` |
| **② 整盘一致性备份与恢复** | 先 `sync()` 刷新数据与双槽元数据，再原子拷贝生成整盘快照并计算校验和；支持一键校验恢复并自动遍历 `/jobs/*` 核验所有已完成作业的 `result.ppm` 完整可读 | `src/inode_fs.cpp`, `src/server_jobs.cpp`, `/api/admin/backups*` |
| **③ 服务端异常退出后续跑** | 接受完整保存的 `queued/running` 作业；调度服务遭 `SIGKILL` 异常退出后重新启动时，`ServerJobs::load()` 自动扫描 `/jobs/<id>/tiles/*.rgb` 识别已有效落盘的图块并跳过，调用 `submit_partial()` **仅重新计算缺失图块**并拼出逐字节一致结果 | `src/server_jobs.cpp`, `src/scheduler.cpp`, `tests/extensions.py` |
| **④ 多调度策略横向比较** | 在 `Scheduler` 中实现 5 种调度策略：**纯 FIFO**、**严格双优先级 (`strict_priority`)**、**优先级 + Aging 防饥饿老化 (`aging`)**、**剩余图块最少优先 (`sjf`)**；新增 PCS 启发的 `predictable_wfq`；对同一组真实图像、到达计划和进程数执行两轮 Linux Worker 实测，保留原始事件及独立串行校验。基准范围为计算/IPC，不含镜像保存，不使用固定 55ms 模型 | `src/scheduler.cpp`, `GET /api/admin/policy-bench` |

---

### 3. 在老师要求基础上额外新增的创新拓展功能（超纲加分项）

以下功能均超出课程文档基础清单，针对操作系统深度、图像处理严谨性与现场答辩体验进行了专项增强：

1. **Halo 邻域卷积算子族 + Halo 拼缝对比实验室（呼应 §2.2 邻域一致性难点）**
   - 在基础 `invert`（反色）和 `grayscale`（灰度）之上，新增 4 种依赖邻域像素的卷积算子：**5×5 模糊 (`blur`，2px Halo)**、**Sobel 边缘检测 (`sobel`，1px Halo)**、**锐化 (`sharpen`，1px Halo)**、**浮雕 (`emboss`，1px Halo)**。
   - 派发图块时从原图边界钳位提取 Halo 邻域像素一并发送给 Worker，计算完成后剥离 Halo 返回核心块，确保分块并行结果与整图串行计算 **0 字节差异**。
   - 前端内置 **「Halo 邻域拼缝证明实验室」**，放大对比“无 Halo 明显十字拼缝误差” vs “启用 Halo 0 像素误差”。
2. **后端独立串行逐字节校验器 + 原图/结果卷帘对比**
   - 新增 `GET /api/jobs/{id}/verify`：服务端读取 `/jobs/<id>/input.ppm` 运行独立整图串行算法，与磁盘中的 `result.ppm` 逐字节比对并返回差异字节数与校验哈希。
   - 前端支持拖动**原图/结果卷帘滑块**直观对比处理效果。
3. **作业运行期动态生命周期管控（动态提权 / 暂停恢复 / 取消并回收磁盘块）**
   - **动态提权 (`POST /api/jobs/{id}/boost`)**：运行中将普通作业实时升级为高优先级，未派发图块立即迁入高优就绪队列。
   - **暂停/恢复 (`POST /api/jobs/{id}/pause`)**：暂停该作业后续图块派发而不中断已在跑图块。
   - **取消/删除与 Inode 递归回收 (`DELETE /api/jobs/{id}`)**：支持终止未完成作业或清理历史作业，调用 `ImageDisk::remove_tree()` 自动释放目录、图块文件与数据块位图。
4. **动态 Worker 进程池扩缩容（2 / 4 / 6 / 8 进程）+ 演示延时热调节（`0–5000ms`）**
   - 管理员可在网页端无需重启服务，动态增删真实 Linux Worker 子进程数量，并实时拖动调节演示延时（答辩演示 `500–700ms`，性能测试一键归零 `0ms`，对应 §7）。
5. **多类型故障注入实验室（Watchdog 看门狗超时 + 真实错误像素语义拒收）**
   - 除 `SIGKILL(9)` 强杀外，新增 **`SIGSTOP` 假死超时看门狗**：向忙进程发送 `SIGSTOP` 模拟死锁挂起，主循环 Watchdog 在 1.5s 受控冻结超时后自动 `SIGKILL` 回收并重派；
   - 新增 **合法报文内错误像素注入**：真实 Worker 在 SIGUSR1 后翻转一个结果字节，独立整图参考触发 `semantic_violation`，拒收后重新派发；不再只生成一条模拟拒收事件。
6. **Linux `/proc/<pid>` 真实内核进程资源遥测**
   - 服务端直接读取每个真实 Worker 进程的 `/proc/<pid>/status`（`VmRSS` 常驻内存）和 `/proc/<pid>/stat`（内核状态 `R/S/T`），结合累计 Socket IPC 吞吐字节数在前端表格实时呈现。
7. **文件系统 `fsck`、写阶段故障注入一致性实验台与强制用户磁盘配额**
   - 新增 `ImageDisk::fsck()`（命令行 `--fs-fsck` 与 `GET /api/admin/fs/fsck`）：核验超级块、双槽元数据版本号与校验和、目录树与块链可达性、孤立块与交叉引用。
   - 新增 **写阶段故障注入实验台（`POST /api/admin/fs/crash-test`）**：支持在 `before_block_write`（写块前）、`after_block_write`（写块后）、`before_meta_publish`（元数据发布前）注入真实异常退出，重新挂载后自动执行 `fsck` 并验证零半写入泄露与已有作业逐字节无损。
   - **真实强制用户磁盘配额（`POST /api/admin/quota`）**：支持为 `alice`/`bob`/`admin` 配置真实磁盘上限（跨重启持久化），超额提交返回 HTTP `507`（`quota_exceeded: true`），删除旧作业回收块后立即恢复可提交。
   - **整盘快照跨重启持久化与运行中保护**：快照清单持久化保存在 `.backups.tsv` 中（重启不丢失），且当存在活动作业或忙 Worker 时强制返回 HTTP `409` 禁止运行中覆盖磁盘。
8. **真实多进程性能加速比基准 & 可回放调度决策记录**
   - **真实加速比基准（`POST /api/admin/speedup-bench`）**：替换静态图表，使用同一测试图、同一算子在 `delay=0ms` 下真实启动 `1 / 2 / 4 / 8` 个 Linux Worker 进程测算耗时、加速比、并行效率、IPC 流量、串行校验及真实宿主机内核/CPU 信息，支持一键导出原始 JSON 供实验报告引用。
   - **可回放调度决策记录**：每次 `dispatch` 事件附带当时的策略名、高/普通双队队头、空闲 PID 池与中文选择原因，前端支持逐步回放、点击甘特色块定位及一键跳转「高优插队点 / 故障重派点」。
9. **浏览器端任意格式自动转码 & 批量并发提交**
   - 前端支持直接上传本地 `PNG / JPG / WebP / P6 PPM`（Canvas 自动编码为二进制 P6 PPM 发送给 C++ 后端），结果同时提供 `.ppm`（供 `cmp` 校验）与基于完整服务端成图编码的 `.png` 下载，并支持一键多图并发压测提交。
10. **课堂答辩「一键全自动展示 + 分步控制 + 全手动操作 + 快捷键系统」**
   - **一键全自动展示 (`A`)**：带悬浮解说字幕进度条，自动串联「提交普通作业占满进程 → 高优插队 → SIGKILL 故障接力 → 展开单块履历 → 卷帘对比与串行校验」，全程可随时暂停/单步/接管。
   - **分步按钮 + 全手动表单**：画布页与调度页顶部均提供实时进程胶囊条与分步操作按钮，同时保留完整手动登录、上传、选算子、点击单个 Worker 强杀等全部手动入口。

---

## 二、构建、测试与运行方式

### 1. 环境依赖
- **Linux**（支持 WSL2 / Ubuntu / Alpine 等），支持 C++17 的编译器（`g++` / `clang++`），`CMake 3.16+`，`Python 3`。

### 2. 编译并运行全部 6 套自动化验收测试（CTest）

```bash
cmake -S . -B build
cmake --build build -j
(cd build && ctest --output-on-failure -V)
```

测试套件覆盖（新增 `image_mvp_research` 验证三阶段真实恢复、错误像素、推测双赢序/任一退出/取消、ETA 和实测指标复算）：
- `image_mvp_smoke`：4 个真实 PID、20 块（含 `1×1` 边角块）、串行逐字节相等与边界输入；
- `image_mvp_scheduling`：双优先级非抢占插队、外部 `SIGKILL` 故障恢复、灰度化校验；
- `image_mvp_storage`：自建 Inode 多级目录、跨块读写、删除复用、重启挂载与 `ENOSPC` 回滚；
- `image_mvp_network`：多用户独立会话、越权拦截、并发提交、实时优先级、管理员终止与重启下载；
- `image_mvp_extensions`（新增）：`GET /` 托管网页、4 种 Halo 卷积算子逐字节串行校验、动态扩缩容、LRU 命中率对比、整盘备份校验恢复、5 策略真实对比、动态提权/删除回收、以及服务端 `SIGKILL` 崩溃后跳过已提交块增量续跑。
- `image_mvp_preemption`：单并发原 PID 抢占恢复、四并发中止暂停进程、串行结果和服务指标；
- `image_mvp_research`：零块/部分/全块恢复、真实错误像素检测、推测竞算两种胜序及任一进程退出/取消、ETA 和五策略原始指标复算。

### 3. 启动完整 Web 交互系统（C++ 服务端 + HTML 前端）

```bash
# 初始化 16 MiB 自建 inode 磁盘镜像
./build/image_mvp --fs-init demo-server.img 16

# 启动本地 HTTP 服务（500ms 演示延时便于投影观察；测速时可改为 0 或在网页右上角直接拖到 0ms）
./build/image_mvp --serve demo-server.img 8080 --delay-ms 500
```

在浏览器访问：**`http://127.0.0.1:8080/`**
- 预置演示账号：`alice / alice-demo`、`bob / bob-demo`、`admin / admin-demo`（左下角可手动登录或一键切换）。
- *离线预览*：在无 Linux 环境的电脑（如 macOS）上直接用浏览器打开 `web/index.html`，页面会自动降级为内置模拟器的「本地交互模式」，可预览部分界面；研究功能与故障验收必须连接 Linux 后端，离线页面不能作为证据。

---

### 4. 本轮研究增强与真实缺口修复

- **PCS-inspired ETA/WFQ（OSDI 2024）**：首次 ETA 与实际误差可见；WFQ 只作为实验策略，默认严格优先级不变。
- **T2C-inspired 在线检查（OSDI 2025）**：真实结果像素与独立串行参考比较，另有派发/唯一提交/持久化计数账本；可关闭昂贵像素参考比较以测量代价。
- **LATE-inspired 有界推测（OSDI 2008）**：默认关闭；无原始就绪任务且进程空闲时至多一组竞算；首个成功保存结果唯一提交，落败尝试自然结束后丢弃，不抢占。
- **真实进程恢复实验**：网页「容错注入与续跑」中可运行零块/部分/全块但未标完成三种实验，专用镜像和独立进程 SIGKILL 后恢复；不终止当前服务。
- **真实存储写阶段退出**：三个阶段均在专用副本进程中停到精确故障点，由监督进程 SIGKILL，再挂载、fsck 和图像验证。它验证进程崩溃，未验证设备掉电/写重排。
- **推荐验证入口**：`bash scripts/verify_linux.sh /absolute/path/to/build`。自动选择 CMake/CTest 或 g++ + 同七套 Python 入口，保留日志和源码摘要。

新增接口：`POST /api/admin/research`（`semantic_checks=0|1`、`speculation=0|1`、`threshold_ms=20..5000`、`high_weight=1..16`）；`POST /api/admin/recovery-demo`（`phase=zero|partial|final`）。状态返回研究计数，作业返回首次 ETA、预测样本数、实际耗时与误差。配置为本次运行期实验配置，重启恢复安全默认值。

## 三、课堂答辩快捷键速查表（网页中按 `?` 随时查看）

| 快捷键 | 功能 |
|---|---|
| `A` | **一键全流程自动演示**（带字幕导览，支持暂停/跳过/停止接管） |
| `1` ~ `5` | 切换 5 大主视图（画布 / 调度与进程 / 存储与 FS / 策略基准 / 容错续跑） |
| `N` | 打开「手动提交新作业」抽屉 |
| `P` | 一键两步连发「普通 + 高优插队」 |
| `K` | 向当前首个忙 Worker 发送 `SIGKILL(9)` 演示故障恢复 |
| `W` | 注入 `SIGSTOP` 假死故障，演示 Watchdog 看门狗超时自动强杀恢复 |
| `B` / `Space` | 当前活动作业动态提权至 High / 暂停或恢复派发 |
| `V` | 对当前已完成作业执行后端独立串行逐字节校验 (`0 byte diff`) |
| `D` | 一键在 `600ms`（投影观察）与 `0ms`（性能基准）演示延时间切换 |
| `G` / `C` / `T` | 切换网格 PID 叠加 / 原图卷帘对比 / 展开当前选中图块执行履历 |
| `Alt+1` / `2` / `3` | 快速切换 `alice` / `bob` / `admin` 登录会话（`L` 打开手动登录弹窗） |
| `?` / `Esc` | 打开或关闭快捷键速查表 / 关闭当前抽屉或弹窗 |

---

## 四、HTTP API 接口一览

### 基础必做接口（向后兼容原有验收脚本）
| 接口 | 用途 |
|---|---|
| `GET /` | 托管 `web/index.html` 可视化工作台 |
| `POST /api/login`、`POST /api/logout`、`GET /api/me` | 会话登录、注销与当前角色查询 |
| `GET /api/jobs`、`POST /api/jobs` | 可见作业列表；上传二进制 P6 PPM 入队（`operation` 支持 `invert/grayscale/blur/sobel/sharpen/emboss`，`priority` 支持 `normal/high`） |
| `GET /api/jobs/{id}`、`GET /api/jobs/{id}/events?after=0` | 作业与单块快照、增量调度事件 |
| `GET /api/jobs/{id}/tiles/{tile}`、`GET /api/jobs/{id}/result` | 已提交图块原始 RGB、完整结果 PPM 下载 |
| `GET /api/admin/state`、`GET /api/admin/events?after=0` | Worker 池状态（含 `/proc/<pid>` 遥测）、双队列与全局事件 |
| `POST /api/admin/terminate` | 校验 `pid/job/tile/attempt` 后发送 `SIGKILL` 终止忙进程 |

### 新增拓展接口
| 接口 | 用途 |
|---|---|
| `GET /api/jobs/{id}/input`、`GET /api/jobs/{id}/verify` | 获取原始输入图像、执行独立串行逐字节校验 |
| `POST /api/jobs/{id}/boost`、`POST /api/jobs/{id}/pause`、`DELETE /api/jobs/{id}` | 动态提权、暂停/恢复派发、取消/删除作业并回收磁盘块 |
| `POST /api/admin/config` | 运行期动态调节 `delay_ms`、`policy`、`workers` (`2..8`)、`cache_capacity` |
| `POST /api/admin/fault` | 注入 `hang`（`SIGSTOP` 看门狗超时）或 `corrupt`（真实错误像素）或 `slow`（真实 Worker 额外等待 900ms）故障 |
| `GET /api/admin/fs`、`GET /api/admin/fs/file`、`GET /api/admin/fs/fsck` | Inode 目录树、位图、配额、文件读取与在线 `fsck` 校验 |
| `POST /api/admin/fs/crash-test`、`POST /api/admin/fs/lru-bench`、`POST /api/admin/quota` | 写阶段崩溃注入一致性实验、LRU 同序列对比、强制用户磁盘配额配置 |
| `GET/POST /api/admin/backups`、`POST /api/admin/backups/restore` | 整盘一致性快照创建（持久化清单）、列表与空闲校验恢复（运行中 409 保护） |
| `GET /api/admin/policy-bench`、`POST /api/admin/speedup-bench` | 5 种调度策略同负载真实实测、真实 `1/2/4/8` Linux Worker 加速比基准 |

---

## 五、原有命令行工具（全部保留）

```bash
# 命令行并行处理与双优先级演示
./build/image_mvp input.ppm output.ppm
./build/image_mvp --gray input.ppm gray.ppm
./build/image_mvp --priority-demo normal.ppm normal-out.ppm high.ppm high-out.ppm --delay-ms 1000

# 自建 Inode 镜像独立命令行操作
./build/image_mvp --fs-init course.img 2
./build/image_mvp --store course.img input.ppm
./build/image_mvp --fs-ls course.img /jobs/1
./build/image_mvp --export course.img 1 exported.ppm
```

HTTP 服务依赖单头文件库 [cpp-httplib v0.67.0](https://github.com/yhirose/cpp-httplib/releases/tag/v0.67.0)（MIT 许可证见 `third_party/cpp-httplib/`）。

## 局域网答辩演示

[老师扫码上传、电脑查看调度和故障恢复](docs/LAN-demo.md)。可选访客入口单独启动，默认本机模式继续可用。

## 抢占式优先级与服务指标

管理员打开「调度与进程」，关闭推测竞算，选择抢占式优先级（`preemptive`）。保留 4 个并发名额，按 P。普通作业占满名额后，高优图块到达，调度器只在空闲名额不足时暂停正在执行普通图块的 Linux 进程（SIGSTOP，/proc 状态 T）。为高优图块临时增开进程，最多 N 个执行名额和 N 个暂停进程。高优需求下降时用 SIGCONT 恢复原 PID，同一图块的 attempt 不变，回收空闲进程。单块履历应有 dispatch → preempt → resume → commit。持续到达的高优任务可能使普通任务长时间等待。请等任务结束后再切出抢占模式或调整并发数。

默认 `strict_priority` 保持非抢占语义，可用相同输入按 P 对照。A 键综合演示使用默认策略。五策略基准仍只比较原有策略，报告旧数据不包含抢占。这里控制的是应用工作进程，不改变 Linux 内核 CPU 时间片策略。演示延时便于观察，性能测量应关闭延时。

管理员接口 `/api/admin/state` 的 metrics 为当前服务进程统计，重启清零。平均响应时间从新建作业到第一次派发，含输入落盘，不含客户端上传和恢复的历史作业。作业详情 response_ms 为 -1 表示尚无样本。吞吐量为最近 60 秒完成的作业数除以窗口秒数，启动未满 60 秒取实际运行时长。故障次数为执行中进程退出与像素校验错误之和，最终失败作业另计。抢占与恢复单独计数，不算失败或重试。
