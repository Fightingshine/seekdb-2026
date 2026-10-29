# AMD V5 组合版第二轮：修复完整 SQL profiler 与扩大验证

记录日期：2026-10-29（北京时间）。上一组合提交 `f36eaedc56b6d152924e2881fe829f99e613861b` 保留为回退点，本轮在独立分支 `amd-cagra-opt-v5-combined-iter2` 继续；没有强推或修改队友分支。正式 Hidden 与官方成绩仍未验证。

## 1. 本轮结论

本轮主要成果是消除完整 SQL profiler 的真实启动阻塞，而不是用噪声包装新的性能收益。保持上一轮 CAGRA 参数、FP32 语义、无损存储及 DDL 优化；不采用没有充分收益的参数试验。

- 完整 SQL 外部 profiler 首次通过128维与256维两个路径的 GPU 建图、查询、快照重载验证。
- 三组250K、每K4096条串行 SQL 配对与12项 CPU/GPU 功能回归再次通过。
- 普通本地检查27/27，ASan/UBSan检查27/27，未禁用 LeakSanitizer。
- 新种子的四类250K组件留出集通过相对 Recall 检查。它们不是官方 Hidden，也不是完整 SQL 性能数据。

## 2. 启动故障的闭环定位

原版与冻结 V5 在 `rocprofv3` 注入时都在 `ObTimer::init` 中止。对私有诊断副本的定点日志显示：Timer 的队列、token、worker pool 初始化均成功，首个 `Thread::start` 的 `pthread_create` 却返回 `EINVAL=22`（此时 errno 仍为0），上层返回 `OB_ERR_SYS=-4015`。

- 实际受保护栈：228,352字节。
- 只读诊断测得 profiler 注入后，真实 seekdb 进程的最小线程栈需求：267,392字节。
- 所以 `pthread_attr_setstack` 成功并不代表该栈足以容纳已加载库的静态 TLS/TCB。独立 native 诊断也观察到 profiler 加载使最低栈需求上升。

生产修复仅在现有 POSIX 自管栈路径中，遇到 `pthread_create` 返回 EINVAL 后扩容受保护栈、更新线程栈元数据并重试，最多8MiB。正常成功路径不增加分配；EAGAIN/ENOMEM等其他创建错误不重试；分配、属性设置和最终失败均保留清理与原错误路径。没有增加全局默认栈大小，没有检测 profiler/数据集，没有依赖 glibc 私有查询接口，也没有改变系统安全设置或规避 Timer 初始化。

先用提取的真实 `Thread::start` 方法构造短栈回归，观察失败；再修复并验证扩容成功、正常快路径、重试上限、非EINVAL错误、分配/属性初始化/属性设置失败清理。生产诊断日志已移除；所有临时探针保留在本地运行目录，不进入参赛代码。

## 3. 完整 SQL GPU profiler 证据

| 路径 | 构建阶段 dispatch | 建图 local-join | CAGRA搜索 | 重载阶段 dispatch | 重载建图 | 重载搜索 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 公开128维10K SQL | 308 | 5 | 32 | 243 | 0 | 32 |
| 合成256维250K SQL | 334 | 3 | 32 | 243 | 0 | 32 |

这是运行真实 seekdb SQL 进程的外部 `rocprofv3`，不是仅对 bridge 或 mock 的推断。每阶段 Top-10/Top-100 各16条 SQL，验证完整唯一合法 ID。重载阶段没有重新建图。正式组织方抽检仍以其环境与程序为准。

新增 `profile_gpu_sql.py` 可复现入口也在在线平台跑通128维10K建图/重载。驱动最初记录到测试进程未在首次 SIGTERM 后按时退出；修正为仅对“同一二进制＋独立数据库目录”精确匹配的进程，必要时再发送一次 SIGTERM。未使用 SIGKILL、未停止其他数据库或Jupyter，复测新目录通过。`profiler_exit=-15` 是测试请求停止后的结果，必须同时满足 CSV 和 dispatch 完整性检查，不能用它掩盖启动或查询失败。

## 4. 原生完整 SQL 配对

沿用 gfx1100、ROCm7.2.4、16核 CPU quota 与相同的 FP32 数据和固定 SQL。每版使用独立新数据库。数据集交换先后顺序，Top-10/Top-100各4096条串行查询。构建包含 DDL 与首条查询；QPS 含客户端取回与基础 ID 校验，精确FP64真值和Recall计算在计时外。

| 数据 | V5构建秒 | 上一组合版秒 | 本轮秒 | 相对V5构建 | 相对V5查询综合 | 相对上一组合查询 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 公开 SIFT 250K×128 | 48.184 | 3.734 | 3.785 | 12.731× | 8.050× | 0.995× |
| 合成 250K×256 | 48.905 | 3.694 | 3.718 | 13.154× | 5.177× | 0.997× |
| 合成 250K×128 | 47.857 | 3.587 | 3.744 | 12.782× | 8.987× | 1.018× |

本轮相对上一组合版的查询表现约0.995×～1.018×，属于基本持平，不宣称显著加速。相对冻结 V5 的高收益来自上一轮保留的联合优化。本轮三组数据的绝对/相对 Recall、查询回归下限、完整唯一 ID、重启前后 Recall 和 GPU 快照检查全部通过，静态阶段没有观察到 CPU 回退。资源为100ms采样，不能代替官方峰值核算。

完成采样和重启验证、确认本任务对应进程已退出后，只清理本轮新建测试数据库的临时 store 以控制空间占用；保留全部日志、输入、源码和状态记录，没有清理上一轮或用户的数据库。

## 5. 新分布验证与未保留试验

额外使用不同种子的单位球归一化256维、聚类256维、各向异性128维、低秩256维；每组250K向量、512查询，使用原始FP32和精确FP64真值。当前参数全部通过相对冻结基线最多下降0.005的 Recall 检查，Recall@10均为1.0，@100约0.99998～1.0。

- `search_width=2`：这些组件测试中质量没有明显下降，但吞吐差异小、无稳定收益，不保留。
- 更大图/8轮NN-descent：新分布上没有值得付出构建成本的质量收益，不保留。

这些组件 QPS 在筛选负载下取得，不作为正式 SQL 性能或官方成绩。本轮未更改上一轮的5/3轮、32/64图度数、8192/16384候选窗口或 MULTI_CTA 参数。

## 6. 复现与交付边界

使用原有固定 CMake 命令完成重新配置和增量编译；不声称又做了一次最终版本独立干净全量编译，没有修改 hipVS SDK 或评测 SQL。源代码 SHA-256、实际二进制 SHA-256、全部开发数据和 profiler 汇总见 `VALIDATION_V5_COMBINED_ITER2.json`。

本地验证：

```bash
python3 tools/hipvs_bridge/tests/run_local_checks.py --output /tmp/combined2-host
python3 tools/hipvs_bridge/tests/run_local_checks.py --output /tmp/combined2-asan --sanitize
```

完整 SQL profiler 入口（独立测试目录中放置完整匹配的 `candidate-full/seekdb` 与 `candidate-bridge/libseekdb_cuvs_bridge.so`，使用未占用端口）：

```bash
python3 docs/gpu-vector-index-hipvs-cuvs/contest/profile_gpu_sql.py --run-dir /work/combined2 --base-npy /work/combined2/data-prepared/public-sift128/base.npy --queries-npy /work/combined2/data-prepared/public-sift128/queries.npy --evidence /work/combined2/profile128 --rows 10000 --port 28860
```

256维时把输入换为准备好的合成256维文件、`--rows 250000`、独立 evidence 和端口。输入准备与原生 SQL 配对仍使用上一轮 `prepare_combined_data.py` / `benchmark_combined_v5.py`，前者不需要 GPU，后者需要完整匹配构建的三个版本和对应 bridge；开发依赖安装默认使用国内镜像。

正式 Hidden、官方冻结 SIFT 子集、官方计分、完整分区/DOP>1/rebuild故障注入、长稳与多GPU仍未覆盖。完整 SQL profiler 的开发阻塞已经解决，但不能据此宣称官方全部检查或满分已通过。CPU `lib=vsag`、有无主键、空向量、DML、删索引重建与重启功能回归12项通过；动态 DML 回退不混入静态 GPU 计分阶段。

本次不操作赛事提测平台，不提交输入数据、二进制、凭据、在线地址、诊断动态库或原始运行日志到答题仓库。
