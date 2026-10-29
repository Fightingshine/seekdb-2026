# AMD V5 组合优化与在线验证

> 历史记录：本文件保留上一轮当时的结论；完整 SQL profiler 的后续修复及当前结果见 `COMBINED_ITERATION2_V5.md`。

记录日期：2026-10-29（北京时间）。这是开发自测记录，不是官方成绩。

## 1. 版本与组合原则

- 冻结 V5：`634888d9b037153fa143d2c913ba4b25503e1d62`。
- 参赛者旧版/回退点：`cebc741ac2ee3c1fc382ee6f3acb72a932c2a67d`。
- 队友参考：`submit/amd-v5-r12-20261029`，`38d3ad3a43591e45cb6a46eed2b3342b049aa560`。
- 新本地分支：`amd-cagra-opt-v5-combined`，保留旧分支与队友分支，不强推改写它们。
- 对代码逐项组合，不直接 cherry-pick 覆盖：生产源码 LF 归一化 SHA-256 见 `VALIDATION_V5_COMBINED.json`。

保留旧版的可复用大栈 worker、每个索引的显存复用、句柄互斥、线程设备恢复、错误清理、Top-K 与 ID/距离完整性检查，以及只在已加载 SDK OpenMP 运行时内临时设置并恢复线程预算的处理。

从队友方案吸收并收窄范围：

1. DDL 输入按 `(VID, FP32 vector)` 批量送入：最多1024行、临时向量区约1MiB；空值、LOB、维度和 VID 继续校验。
2. 只有稠密 L2 `lib=cuvs` 的 snapshot 输入、非分区、DOP=1 才跳过宽行 Sort；保留 exchange、sampling 与 slice-id 协议。
3. 并发辅助表提交仅限稠密 L2 GPU 新建索引；CPU、分区、hybrid、rebuild 与参数解析失败保留原串行路径。无主键时仍等待真实已提交依赖完成。
4. GPU 图按约4MiB分块直接写入输出流；紧凑快照重载走 host graph→SDK 自有设备副本，避免中间临时文件；没有重算近邻或跨轮缓存图。
5. 内部向量存储只有在每个原始 FP32 值逐位无损往返、包括符号零时才用 FP16；任一值变化、上溢、下溢或非有限值即保留原 FP32。建图、搜索和对外接口仍为 FP32/L2。

## 2. 参数不是原样照搬

| 项目 | 128维及以下 | 大于128维 |
| --- | ---: | ---: |
| graph_degree | 32 | 64 |
| intermediate_graph_degree | 64 | 64 |
| nn_descent_niter | 5 | 3 |
| itopk 最小窗口 | 8192 | 16384 |
| 检索算法 | MULTI_CTA | MULTI_CTA |
| search_width | 4 | 4 |

实际窗口仍取不小于 `4*Top-K` 且按32对齐的值，每次请求重新计算，不缓存查询结果。策略只依赖形状，不读取数据集标识或向量内容来选择建图/查询参数。

真实 GPU 的512查询筛选中，R12 原低维 `32/64/5 + itopk=512` 在随机128维数据上的 Recall@10/@100 约为 `0.7451/0.6447`，不能直接采用。只减到20轮而不改变查询方式的另一候选，在随机256维数据上也明显违反相对 Recall 门槛。最终扩大低维查询窗口，再进行全部4096查询的完整 SQL 验证。

## 3. 完整 SQL 开发配对

环境：AMD `gfx1100`、ROCm7.2.4、16核 CPU quota、CMake3.31.10。使用相同原始 FP32 数据、非连续外部 ID、SQL 和索引参数；每版新建独立数据库目录，查询为逐条串行 SQL。每组 Top-10、Top-100 各4096条。SIFT 使用公开集前250K/前4096查询；合成数据用固定种子，均不是组织方冻结 SIFT 子集或 Hidden。

QPS 包含客户端发送、取回结果和基础 ID 校验；精确 FP64 真值在计时外生成，Recall 计算不计入查询计时。表中构建时间包含 DDL 和第一条查询。

| 数据 | V5 构建秒 | 旧版构建秒 | 组合版构建秒 | 相对V5构建 | 相对V5查询综合 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 公开 SIFT 250K×128 | 46.465 | 42.641 | 3.704 | 12.544× | 8.404× |
| 合成 250K×256 | 52.217 | 43.755 | 3.856 | 13.543× | 5.021× |
| 合成 250K×128 | 48.397 | 43.580 | 3.445 | 14.048× | 8.687× |

查询综合倍率为 Top-10/Top-100 两个 QPS 比值的几何平均。

| 数据 | K | V5 QPS | 组合版 QPS | V5 Recall | 组合版 Recall |
| --- | ---: | ---: | ---: | ---: | ---: |
| 公开 SIFT 250K×128 | 10 | 139.63 | 1541.68 | 0.99995117 | 0.99992676 |
| 公开 SIFT 250K×128 | 100 | 126.97 | 812.26 | 0.99997070 | 0.99997070 |
| 合成 250K×256 | 10 | 125.10 | 714.41 | 0.95051270 | 0.99975586 |
| 合成 250K×256 | 100 | 116.69 | 515.07 | 0.89827881 | 0.99920166 |
| 合成 250K×128 | 10 | 134.75 | 1576.51 | 0.99113770 | 0.99177246 |
| 合成 250K×128 | 100 | 126.50 | 815.87 | 0.96634766 | 0.98238037 |

三组开发数据的 ID 完整/唯一、对应绝对 Recall、相对同轮基线最多下降0.005、查询回归下限、重启前后 Recall 检查均通过。静态评测阶段日志没有出现 CPU VSAG 回退。公开 SIFT 实际写入无损 FP16 快照；两组合成数据回退为原始 FP32 存储。

资源每100ms采样：候选进程 RSS 与显存相对基线均未超过1.2倍，但该采样不是官方峰值核算。

额外交换顺序、使用全新数据库目录复测构建（不是另一轮完整 QPS）：

- 公开 SIFT 250K×128：V5 `45.660s`，组合版 `3.616s`，`12.626×`。
- 合成 250K×256：V5 `47.636s`，组合版 `3.641s`，`13.084×`。

## 4. 编译与功能验证

- 本地普通检查26/26；ASan/UBSan检查26/26；未禁用 LeakSanitizer。
- 新增/扩展检查覆盖流式图分块、导入失败清理、非法边、原紧凑格式兼容、全部有限 FP16 位模式、符号零、无损与溢出回退、DDL batch/plan 和 GPU 辅助表门控。
- DDL 独立 host harness 曾遇到 WSL 下 ASan/PIE 启动冲突；只对 sanitizer 测试可执行文件使用固定地址构建，生产/官方编译参数没有更改。
- 在线从 V5 干净源码完成组合内核全量构建；最后的搜索参数/无损存储更新后按官方不变的 CMake 命令重新配置与增量编译链接。不是声称最终版本又单独 clean-build 了一遍。
- V5 与旧候选二进制来自此前已校验的本地构建备份；旧候选内核与 iteration1 相同，本轮重新编译匹配 `cebc741ac` 的 bridge。依赖准备走国内镜像及锁定校验，实际 CMake/编译使用离线 vendor。
- 12项真实 SQL 功能回归通过：GPU/CPU × 有主键/无主键建索引查询、无主键空向量、GPU删插可见、CPU更新、GPU删索引重建，以及多表重启查询。
- 动态 DML 功能检查允许既有 CPU fallback，不把它混入计分静态 GPU 路径结果。

## 5. GPU profiler 的明确边界

最终 bridge 的真实外部 profiler 通过：写入阶段76个 dispatch，含5次 NN-descent local-join 和 CAGRA search；读取阶段13个 dispatch，有 CAGRA search、无 NN-descent 重建。

**完整 SQL profiler 仍未完成。** `rocprofv3` 注入后，组合候选在 `ObTimer::init` 初始化时退出；独立冻结 V5 控制组同样退出。该现象不是本次改动独有，但根因尚未定位；没有改变 ptrace、安全策略或公共数据库线程机制来绕过。bridge profiler 不能替代官方完整 SQL GPU 抽检门槛。

尚未验证官方 Hidden、官方计分、完整分区/DOP>1/rebuild故障注入、长稳和多GPU。当前结果支持作为下一次提测候选，不能宣称官方全部硬门槛或满分已通过。

## 6. 快照与部署注意事项

- 继续读取官方 `OBCUVS02` 和参赛者旧版 `OBCUVS03/SKCGR001`。
- 新 FP32 紧凑快照保留参赛者旧 `OBCUVS03` 的字节布局；新无损 FP16 快照使用独立 `OBCUVS05`，避免和双方的03/04布局重名。
- 队友 R12 的 reserved>0/raw-edges `OBCUVS03/04` 不属于本 reader 的兼容格式；需要重建索引，不能直接复用其已建数据库。
- 新增 `copy_graph/from_graph` C ABI；必须完整匹配编译 seekdb 与 bridge，不要只替换 `.so`。比较和首次部署用新数据库目录。

## 7. 复现入口

赛事构建仍使用 `build_v5.sh` 中固定的 CMake 命令，不追加编译参数。开发测试环境需要 NumPy/PyMySQL；它们不是生产新增依赖。测试环境安装默认使用国内镜像：

```bash
python3 -m pip install -i https://pypi.tuna.tsinghua.edu.cn/simple numpy PyMySQL==1.1.2
python3 tools/hipvs_bridge/tests/run_local_checks.py --output /tmp/combined-host
python3 tools/hipvs_bridge/tests/run_local_checks.py --output /tmp/combined-asan --sanitize
```

完整 SQL 可复现脚本：`prepare_combined_data.py`、`benchmark_combined_v5.py`、`sql_validation_common.py`。`--run-dir` 使用独立测试目录；布局为 `baseline-full/seekdb`、`previous-full/seekdb`、`candidate-full/seekdb`，以及对应的三组 `<name>-bridge/libseekdb_cuvs_bridge.so`，放置从三个版本完整匹配构建的产物。不要把它们加入答题仓库。

```bash
python3 docs/gpu-vector-index-hipvs-cuvs/contest/prepare_combined_data.py   --sift-base /data/sift-base.npy --sift-queries /data/sift-queries.npy   --output /work/combined-run/data-prepared
python3 docs/gpu-vector-index-hipvs-cuvs/contest/benchmark_combined_v5.py   --run-dir /work/combined-run --port 28840
```

准备脚本使用公开 SIFT 前250K/前4096查询并生成固定种子合成数据、精确 FP64 ground truth；测试会创建独立 `sql-pairs-combined` 子目录，重复运行须换新工作目录保留旧证据。输入向量、GT、在线地址、凭据、二进制和原始运行日志均不提交到答题仓库。

机器可读结果见 `VALIDATION_V5_COMBINED.json`。本次只完成开发与在线验证，不操作赛事提测平台；正式提测由参赛者自行发起。
