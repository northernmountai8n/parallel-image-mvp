# 并行图像处理与故障恢复系统 MVP

[查看按组员分工维护的 TODO](TODO.md)

这是 Linux 上的命令行版本。父进程把 PPM 彩图分成最大 64×64 的图块，通过 Unix 域套接字交给四个真实子进程，再按坐标拼接并导出。每个 worker 同时处理一块。空闲时先从高优先级队列取块，同级按 FIFO，已经派发的块继续执行。

## 构建和验证

依赖 Linux（可在 WSL 中运行）、支持 C++17 的编译器、CMake 3.16+。验收脚本需 Python 3。

```bash
cmake -S . -B build
cmake --build build -j
(cd build && ctest --output-on-failure -V)
```

也可以用编译器直接运行同一个验收脚本。

```bash
mkdir -p build
g++ -std=c++17 -Wall -Wextra -Wpedantic -pthread -isystem third_party/cpp-httplib src/*.cpp -o build/image_mvp
python3 tests/smoke.py build/image_mvp build/demo-output
```

测试会生成 257×193 的样图，核验 4 个真实 PID、20 个图块、右下角 1×1 图块，以及成图和独立串行基准的逐字节相等。另检查 1×1 输入、含注释的 PPM 头和截断输入。样图、并行结果、串行参考、真实派发及提交记录都在 `build/demo-output/`。

2026 年 11 月 27 日，基础版在 WSL2（Linux 6.6.87.2，Alpine g++ 14.2.0）使用 CMake Debug 构建，编译警告视为错误，基础测试连续运行 20 次均通过。[基础版事件记录](evidence/events.log)

当前版本在同一个 WSL2 环境中通过 CTest，基础测试和调度测试各连续通过 5 次。调度测试先验证高优作业在四个普通任务已经派发后进入队列，下一次派发取高优块。随后再次运行，测试脚本从外部向自己创建的一个忙 worker 发送 SIGKILL，核对退出、补进程、同优先级重排和唯一提交。两次运行都与独立串行参考校验，并测试灰度化。日志生成在 `build/scheduling-output/`。[优先级实测](evidence/priority.log) · [故障恢复实测](evidence/recovery.log)

处理自己的图像时，输入使用单张二进制 P6 PPM、Maxval 255、每边 1–4096 像素，头部与像素之间用单个换行分隔。

```bash
./build/image_mvp input.ppm output.ppm
./build/image_mvp --gray input.ppm gray.ppm
```

运行过测试后，可以复用自动生成的两张样图。以下命令为每块增加 1 秒演示延时，便于观察队列和 PID。省略 `--delay-ms` 时默认无延时。

```bash
./build/image_mvp --priority-demo build/scheduling-output/normal.ppm normal-out.ppm \
  build/scheduling-output/high.ppm high-out.ppm --delay-ms 1000
```

从 `job=2` 的 `job_queued` 事件往后看，下一条派发属于高优作业。故障场景中，`worker_exit` 记录原 PID、尝试号及信号，`requeue` 记录递增后的尝试号，随后可按作业号与块号找到重新派发及成功提交。每块最多尝试三次，每次命令最多补进程 16 次，超出限制时报错。

## 保存到 inode 镜像

以下命令复用基础测试生成的样图。初始化命令创建新镜像。保存和导出是两个独立的命令，每次都会重新打开同一镜像。

```bash
./build/image_mvp --fs-init course.img 2
./build/image_mvp --store course.img build/demo-output/input.ppm
./build/image_mvp --fs-ls course.img /jobs/1
./build/image_mvp --export course.img 1 exported.ppm
cmp exported.ppm build/demo-output/serial.ppm
```

`--store` 可在输入路径后加 `--gray`。默认镜像容量为 256 MiB，示例为 2 MiB。`--fs-mkdir`、`--fs-ls`、`--fs-put`、`--fs-get` 和 `--fs-rm` 可以独立演示目录与文件操作。删除目录前需清空其内容。

- 磁盘块为 4096 字节。镜像从超级块开始，随后是两份带版本和校验值的元数据区，每份包含位图和 8192 个固定长度 inode，最后是数据区。文件和目录 inode 都指向数据块链，目录记录文件名与子 inode 编号。
- 写入使用新块，保留已发布的块，直到新的元数据版本写入成功。镜像保留一小段目录改写空间，用于避免数据写满后无法删除文件。`sync()` 刷新数据后发布元数据。镜像以独占锁挂载，同一镜像的操作由一个进程协调。
- 每项作业存在 `/jobs/<id>/`，包括 `input.ppm`、`meta.txt`、`tiles/` 和 `result.ppm`。终端出现 `job_saved` 后，其他挂载进程可以读取完整作业。单块的 `commit` 表示当前进程已保存该块，整项作业仍需等镜像发布。课程选做的服务器异常退出后续跑另行处理。

`image_mvp_storage` 覆盖跨块读写、多级路径、删除空间复用、独占挂载、重新打开镜像、作业编号递增，以及 ENOSPC 后保留已有文件和作业。测试在 1 MiB 镜像内使新作业在图块写入期间耗尽空间，重新挂载后确认失败作业未发布。基础、调度和存储测试在 WSL2 中各连续通过 3 次。[保存作业实测](evidence/storage-events.log) · [空间不足实测](evidence/disk-full-events.log)

## 本机 HTTP 服务

服务绑定到 `127.0.0.1`，使用预置演示账号 `alice / alice-demo`、`bob / bob-demo`、`admin / admin-demo`。前两位只能访问各自的作业。管理员可以读取全局状态和终止当前正在处理指定尝试的工作进程。

```bash
./build/image_mvp --fs-init demo-server.img 8
./build/image_mvp --serve demo-server.img 8080 --delay-ms 700
```

另开终端登录并提交。提交响应返回作业 ID，下面以首次提交的 `1` 为例。

```bash
curl -c alice.cookies -d 'user=alice&password=alice-demo' http://127.0.0.1:8080/api/login
curl -b alice.cookies -H 'Content-Type: application/octet-stream' \
  --data-binary @build/demo-output/input.ppm \
  'http://127.0.0.1:8080/api/jobs?operation=invert&priority=normal'
curl -b alice.cookies http://127.0.0.1:8080/api/jobs/1
curl -b alice.cookies -o result.ppm http://127.0.0.1:8080/api/jobs/1/result
```

| 接口 | 用途 |
|---|---|
| `POST /api/login`、`POST /api/logout`、`GET /api/me` | 会话登录、注销与当前角色 |
| `GET /api/jobs`、`POST /api/jobs` | 可见作业列表、上传 P6 PPM 后入队，操作可选 `invert` 或 `grayscale`，优先级可选 `normal` 或 `high` |
| `GET /api/jobs/{id}`、`GET /api/jobs/{id}/events?after=0` | 作业和单块快照、带序号和时间的增量事件 |
| `GET /api/jobs/{id}/tiles/{tile}`、`GET /api/jobs/{id}/result` | 已提交的 RGB 图块、完整 PPM 下载 |
| `GET /api/admin/state`、`GET /api/admin/events?after=0` | 全部 worker 当前尝试、双就绪队列及调度事件 |
| `POST /api/admin/terminate` | 表单参数 `pid`、`job`、`tile`、`attempt` 必须对应同一个忙尝试 |

网页素材可以从图块端点读取真实 RGB。每个块写入镜像后才计入进度。每次启动从镜像恢复已完成作业和所有者，进程事件按本次运行保存。HTTP 上传上限为 4 MiB。演示延时可省略，默认关闭。

2026 年 11 月 28 日在 WSL2 回归，基础、调度、存储和 HTTP 四项测试各连续通过 3 次。HTTP 测试覆盖独立会话、并发提交、权限拒绝、实时优先级、管理员终止与重派、重启后逐字节校验，以及磁盘写满后旧结果可读。[HTTP 实测事件](evidence/http-events.json) · [服务端空间不足实测](evidence/disk-full-server-stderr.log)

## 下一版接入点

| 接入点 | 当前行为 | 后续接入 |
|---|---|---|
| `src/scheduler.cpp` 的 `Scheduler` | 命令行和 HTTP 服务复用双优先级调度、真实工作进程和重派 | 以浏览器同时提交两个不同优先级的任务，展示全局队列 |
| `src/protocol.hpp` 的 `TileHeader` | 消息含作业、图块、尝试及坐标，支持反色与灰度化 | 对接服务端作业编号和输入参数 |
| `src/worker_pool.cpp` 的 `reap` 和 `start` | 使用 `posix_spawn` 启动和补充 worker，管理员接口校验当前尝试 | 管理员网页绑定该接口并展示失败和重派 |
| `src/job.hpp` 的 `TileSink` | 命令行镜像模式和 HTTP 服务均保存有效图块及成图 | 网页将已提交的 RGB 图块绘制到画布 |
| `src/job.hpp` 的 `EventSink` | HTTP 服务返回带序号、时间、PID、尝试号及信号的事件 | 网页绘制时间线并按图块筛选历史 |

HTTP 使用 [cpp-httplib v0.67.0](https://github.com/yhirose/cpp-httplib/releases/tag/v0.67.0)，头文件与 MIT 许可证在 `third_party/cpp-httplib/`。课程网页、画布和管理员点击终止演示记录在 TODO。
