# 图块履历与 PNG 下载交接

本次修复基于 `feat/web-ui-and-os-extensions` 的 `8341761`。对照实验使用本机 Chrome 的独立会话和 WSL2 中的真实 C++ 服务。两版使用相同的 Linux 可执行文件，分别托管对应提交的页面。

| 验收项 | 基线 | 修复后 |
|---|---|---|
| Linux CTest | 5/5 通过 | 5/5 通过 |
| 浏览器确定性回归 | 四项均复现问题 | 跨作业履历、迟到响应、PNG、管理员历史四项通过 |
| Alice 查看另一份已完成作业的图块 | 找不到派发与提交记录 | 可见派发与提交 |
| 延迟第 0 块时导出 257×193 PNG | 12,288 个 RGB 字节不同 | 全部 148,803 个 RGB 字节一致 |
| 首次观测到作业完成即下载 | — | 193×129，块 0 仍在加载，RGBA 全部一致 |

## 复跑

从仓库根目录执行。前五套测试使用现有的 Linux C++17、CMake 和 Python 3。附加浏览器回归需要 Playwright、Pillow 和 Chromium。

```sh
cmake -S . -B build
cmake --build build -j
(cd build && ctest --output-on-failure -V)
python3 -m venv .venv
. .venv/bin/activate
python -m pip install playwright Pillow
python -m playwright install chromium
python tests/browser_regression.py
```

已安装 Chrome 时可设置 `BROWSER_EXE` 指向浏览器可执行文件。浏览器回归使用真实页面和受控 HTTP 响应，能独立调整两个作业的返回顺序、延迟图块、让下载请求失败，以及让旧记录滚出管理员的事件列表。基线和修复后的输出见同目录四份 `.log`。

## 真实服务验收步骤

1. 选用新的测试镜像文件，执行 `./build/image_mvp --fs-init audit.img 64` 和 `./build/image_mvp --serve audit.img 18742 --delay-ms 1200`。在三个独立浏览器配置或会话中访问 `http://127.0.0.1:18742/`，分别登录 Alice、Bob、管理员，确认页面显示已连接 Linux 服务。
2. Alice 提交普通 sunset 样图做反色。4 个 worker 都忙时，Bob 提交同样的高优作业。点击管理员页面上正在处理高优块的 worker 的终止按钮。让 Alice 在第一份作业完成前再提交一份普通作业。
3. 在 Linux 终端核对测试服务器的子进程 PID 与当前在途块，只对本次实验选定的忙 worker 执行 `kill -9 <worker-pid>`。导出调度事件，核对高优作业到达后的下一次派发，以及每个失败块的退出、重排、再派发和唯一提交。核对两个用户只能看到本人的作业，分别下载并与整图逐字节反色参考比较。
4. 用 Alice 刷新页面，查看较新的作业，再切回较早作业，点选第 0 块。用 Bob 点开刚才被终止的图块，检查两次尝试的 PID 和结果。来回切换，检查事件顺序与数量。
5. 在慢速网络下，或在浏览器测试中延迟对应的 `/tiles/0` 请求，待服务端报告完成即点“↓ PNG”。将解码后的像素与同一作业的 `/result` 成图比较。重复一次，在刷新后尚未载入全部图块时下载。

## 此次实测证据

修复版作业 4、5、6 各有 20 块，60 块各提交一次。作业 5 的第 1 块通过管理员页面终止 PID 387，由 PID 627 在第 2 次尝试提交。作业 6 的第 0 块由终端终止 PID 393，由 PID 633 接手。两个用户的跨账号访问请求均被拒绝。三份服务端成图都与从原图独立计算的反色结果一致。

`baseline-events.json` 与 `fixed-events.json` 保留本次作业的服务端事件和浏览器观测。两份 PNG 配合同一份 `reference.ppm` 可独立复核下载差异。另见 `first-completion.json` 的即时下载记录。页面履历仍受服务端保留范围约束，服务重启前已丢弃的事件无法回看。

## English contribution paragraph

I fixed the browser's tile execution history by keeping a separate event cursor for each job and discarding stale polling responses after a selection change. I also changed online PNG export to decode the complete server result before encoding the download. I tested these changes in Chromium and verified priority dispatch, worker recovery and byte-exact output with three isolated browser sessions connected to the Linux service.
