# io_uring 提交架构

## 当前有效配置

服务端 ring 在所属事件循环启动后尝试 `DEFER_TASKRUN`、`SINGLE_ISSUER`
和 `COOP_TASKRUN`。ring-fd 注册代码受条件编译限制。预运行初始化、环境开关或内核拒绝
会选择回退配置，因此不能把这三项写成每个 ring 的必然状态。当前缺少
逐 ring 的实际 flags 诊断。

当前没有启用 `SQPOLL`。`IOPOLL` 只支持可按块设备轮询的操作，不适用于 TCP
socket，因此不能用它优化 HTTP 收发。

## SQPOLL 压测结论

官方说明允许用一个内核轮询线程提交多个 ring，其他 ring 通过
`IORING_SETUP_ATTACH_WQ` 共享。本机按此实现后，压力下出现
`io_uring_submit`、`run_one_impl` 和 `ensure_ring` 的 SIGSEGV；单 worker
也能复现。这排除了“只有多个业务 worker 才出错”，但尚未定位非法访问，
不能归因于 SQPOLL 本身，也不能据此宣布一进程一 ring 就能修复。

每组 ring 各自创建 SQPOLL 线程时，四个业务 worker 和五个 poller 被限制在
四个 CPU 上。H1 官方混合负载从基线 485.42K req/s 降到 115.30K req/s
（-76.2%），同时记录 13,965 次重连。早期记录曾把一次启动变化归到 ring-fd 注册，
但本地编译守卫没有启用注册，不能采用这项解释。该数据足以否掉当前布局，尚不足以把下降单独归因于 CPU
竞争；现有进程 CPU 统计也没有计入独立 SQPOLL 内核线程。

重新尝试前需要：

1. 用 ASAN/debug 构建定位非法访问，保存每种变体的源码和二进制快照。
2. 记录每个 ring 的实际 flags、SQPOLL 内核线程 CPU 和服务端总 CPU。
3. 在同一二进制上做 A/A、交错重复轮次并解释重连。
4. 覆盖连接关闭、取消、TLS、H2 和进程退出，避免只测 curl。

## 接收 buffer ring

每个事件循环默认提供 256 个 8 KiB 块。把块数调到 1024 后，H1 4 worker
三个区块分别是 -14.0%、+10.5%、+10.4%，没有形成稳定收益。1024 块相对
256 块名义上多 6 MiB/loop。RSS 未变化不能否定成本，也不能证明收益来自
接收重挂减少。保持 256；重试需增加可用块低水位、ENOBUFS/重挂计数和同
二进制 A/A。

## 2026-11-16：已定位的接收器生命周期错误

后续诊断推翻了把崩溃笼统归到内核或多 ring 的判断。SQ 满时，旧 async_stop()
直接返回 no_buffer_space，调用方随后析构仍在被内核引用的接收器。Release 现场中，
完成回调地址已经被 Content-Type 的文本覆盖。ASAN 加生命周期检查进一步捕获到
ready=256、space=0、active=true，紧接着发生接收器析构。

修复复用 io_uring_context::enqueue_cancel()，不创建另一套重试或取消设施。
取消请求保留在协程帧里，等待取消确认和接收操作的 terminal CQE 后才能返回。
新增用例不依赖 SQPOLL，通过填满普通 SQ 稳定复现旧实现失败；修复后连续八次通过。

新诊断保留了每个变体的源码、二进制、CMakeCache、SHA256SUMS、命令及日志，位于
/home/cnetmod-sqpoll-investigation-20261116/proof-before 和 proof-after。
共享 SQPOLL 的实际 flags 为 0x10022（含 liburing 添加的 NO_SQARRAY），ring fd
注册关闭。修复后的压力测试没有再触发该生命周期错误，但重连/读错误仍偏多；这不能
作为启用 SQPOLL 的依据。早期没有源码对应的启动崩溃也不能自动并入这个根因。

最终修复保留有空位时的直接批量取消，只有 SQ 满时才进入持有取消节点的私有协程。
Clang 23 Release 的正常停止帧请求尺寸由 152 降到 136 字节；这不是 RSS 或吞吐收益。
133 项协议检查、流写入检查和 ASAN 队列满回归通过。四 worker 的本地性能有不利样本，
且 A/A 区块为 -2.55% 到 +14.15%；不能宣布通过“无回退”性能门禁，也不更新名次。

补充校正：liburing 2.15 将 IORING_REGISTER_RING_FDS 声明为枚举，旧 #ifdef 在本地
并未编译注册路径。因此此前“已启用注册”和“关掉它修复启动崩溃”的说法不能用于解释
这个基线。此次没有启用注册，也没有引入 SQPOLL。

## 2026-11-16：SQPOLL 队列计数的独立验证

在本机建立一个 SQPOLL ring，业务线程和该 ring 的 poller 都只使用 CPU 0。200 批、
每批 128 个 NOP 全部完成且无 CQE 错误。每次 io_uring_submit 后，userspace 的
sqe_tail - sqe_head 都为零，而 io_uring_sq_ready 仍非零，最大为 128。
实际 flags 为 0x10006，features 为 0x3ffff；源码、命令和输出保存在本轮独立目录。

因此，sq_ready 在该模式下不能解释成“尚未发布的提交”。现有 reactor 用它更新
pending_sqes_，又要求 pending_sqes_ 为零才进入等待，可能在 poller 尚未取走已发布
SQE 时反复轮询 CQ。这个检查验证了计数语义，不是 HTTP 吞吐测试；它没有证明历史
-76.2% 全部由此造成，也没有更改生产提交逻辑或启用 SQPOLL。

旧吞吐还同时包含异常重连、未计入的 poller CPU、四个业务线程与五个内核 poller 在
四个 CPU 上竞争，以及已定位的接收器生命周期错误。修复取消安全性不等于这一布局
已经适合生产。评价 SQPOLL 必须先保证无错误，再计算业务线程和全部 poller 的总 CPU。

## 2026-11-17：SQPOLL 的队列压力与共享 poller

这轮分开验证了两条问题。只修正 pending 计数，共享 poller 下仍有大量异常重连；
直接记录到 prepare_sqe 在 pending=0、published=256 时失败。上层 async_read/
async_write 收到 no_buffer_space 后关闭正常连接。SQPOLL 的满 SQ 必须先发布并等待
poller 消费，不能只依赖取消路径的压力队列。liburing 提供 io_uring_sqring_wait，
等待的是 SQ 空位，而不是具体网络操作完成。

加上压力处理后，共享单 poller 的八秒长连接诊断没有异常重连/读错误，但仅约
66.35K req/s；每循环 poller 的同类诊断约 531.42K req/s。这是定位布局影响的对照，
不能作为最终性能收益。单个 poller 会集中处理所有 ring，不能把它当作免费扩展。

WSL 的 fdinfo SQ thread ID 与当前 proc 视图编号可能不同。应从服务器 task group
识别 iou-sqp-* 线程；本机这些线程已经包含在服务端 CPU tick 之内，不能重复相加。

第一版内联压力处理让 prepare_sqe 从 125 增至 336 字节，并使常用路径多保存寄存器。
四 worker 长连接 CPU/请求略高于 1% 门禁，区块间还有明显波动，因此未采用该结果。
将压力处理移入私有 cold/noinline 函数后，该函数为 160 字节；这只是代码大小检查，
不是性能验收。完整对照仍以 /home/cnetmod-sqpoll-repair-20261117/cold 为准。

一次候选正式对照与 ASAN 最后一组短暂重叠，已整轮排除并保留在 cold/overlap-invalid。
后续矩阵持有独占负载锁，并在开始前检查 gcannon；不得把受污染样本算入性能收益。
