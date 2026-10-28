# AMD V5 实现说明

## 身份与边界

- 开发目录：`seekdb-amd-v5`，开发分支：`amd-cagra-submit-v5`。
- 父基线：`amd-cagra-contest-baseline-v5`，完整 SHA：`634888d9b037153fa143d2c913ba4b25503e1d62`。
- hipVS 按官方固定版本 `f96a663d0a4441d6f5344bd3ef552b71ae7b370b` 的公开 C API 使用，不修改或替换库。
- FP32/L2、SQL 接口、数据规模、外部 ID 映射不变；没有将 CPU 计算混入生产 GPU 构建或查询路径。
- 本版本不是旧 V1 提交的直接 cherry-pick；完整保留 V5 离线 DDL、原始数据和图的持久化流程。

## 1. 复用大栈线程，而不是复用图或答案

`CuvsWorker` 使用 32 MiB 栈、同步提交、条件变量和串行调度，统一执行建图、检索、快照写入和重载。

V5 原来每个查询均创建和销毁 pthread；本版本在同一工作线程上执行任务，不改变 GPU 运算本身。
任务参数仍由调用线程持有，`run()` 完成后才允许释放。空任务、线程启动失败、任务异常均返回失败；支持工作线程内的嵌套调用，避免重入死锁。

工作线程不保存输入、邻居或跨索引缓存。已有的注册表锁与快照生命周期仍保留；没有宣称跨索引并行。

## 2. 查询工作显存按索引复用

每个 bridge handle 拥有查询、邻居和距离工作区，只在容量不足时扩容；容量够用时不再执行三组分配/释放。

- 保留 V5 默认资源 stream 和同步复制方式。不沿用旧 V1 中已有变慢迹象的自建 non-blocking stream。
- 保留建图参数：`NN_DESCENT`、`graph_degree=128`、`intermediate_graph_degree=256`、`nn_descent_niter=100`。
- 检索参数保留 V5 质量预算：`itopk_size >= max(512, 4*k)`、`search_width=4`；窗口向 32 对齐。
- 每次查询覆盖输入，使用资源原有 stream 初始化邻居工作区；检索完成并同步后才复制结果，不能重放旧答案，也不依赖其他 stream 的隐式先后关系。
- 对乘法溢出、非法形状、越界行号、重复行号和非有限距离返回错误；错误退出也同步 GPU stream。
- 调用切换 GPU device 后恢复调用线程原 device；并发查询串行访问同一 handle；释放要求没有在途调用。

生产路径中，CPU 只校验结果合法性和映射外部 ID，不计算向量邻居来代替 GPU。

## 3. 消除快照中的重复向量载荷

V5 的外层 `OBCUVS02` 已保存外部 ID 和原始 FP32 向量，内层 `cuvsCagraSerialize(..., true)` 又保存一次向量。

新写入格式为 `OBCUVS03`：

1. 外层沿用维度、行数、ID、原始 FP32 向量的存储语义；
2. 使用公开 `cuvsCagraIndexGetGraph` 取出**本次真实 GPU 建好的图**；
3. 内层 `SKCGR001` 保存行数、维度、图度数、L2 metric、保留位和 uint32 图边，不再保存第二份向量；
4. 重载时用 `cuvsCagraIndexFromArgs` 将外层原始向量和图恢复到 GPU；输入为 host view，由 hipVS 拥有 device copy；
5. stream 同步完成后才释放临时 host 图。没有在重载时 CPU 建图，也没有跨轮次复用图文件。

新 reader 同时支持 V5 `OBCUVS02` 原生快照与新 `OBCUVS03` 快照。
原有 `seekdb_cuvs_serialize/deserialize` C 接口保留，供原测试与其他调用方使用。
**兼容是单向的**：新代码能读 V5 旧快照；未修改的 V5 二进制不能读取新快照。

内层 header 为 40 字节，整张图为 `n * graph_degree * 4` 字节。单次导出只使用至多 8 MiB 的 host 暂存。
在固定 `graph_degree=128` 时，消除的重复向量载荷分别是：

| 规模 | 不再重复存储的 FP32 字节 |
| --- | ---: |
| 250,000 × 128 | 128,000,000 |
| 250,000 × 256 | 256,000,000 |

这些是格式层面的字节数推导，不是性能测试数据。新快照的图数据本身没有压缩、降精度或削减邻接边。

## 4. CPU 路径和失败语义

`lib=vsag` 的建表、建索引和查询实现未改动。GPU 功能关闭时保留可编译的惰性桩。

过滤、删除和增量导致 GPU 索引失效时，沿用 V5 原有的正确性处理，不用旧图冒充新结果。
正式比赛的固定静态 GPU 路径仍必须真正完成 GPU 建图和查询；若出现 CPU 回退，官方硬门槛应判失败，不能把回退结果算作通过。

## 5. 验证分层

- `run_local_checks.py`：编译实际 bridge 和提取的实际 adaptor GPU 代码块，以 test double 检查生命周期、状态、线程、持久化和 ID 映射。**不证明 ROCm 链接、实际 GPU 算法、完整 seekdb 或 CPU SQL 可用。**
- `validate_gpu.py`：在真实 Radeon/ROCm 环境验证桥接层 Top-10/100、批量和逐条查询、原始 FP32 距离、Recall、快照写入/重载。仍不是 SQL 或官方计分。
- `build_v5.sh`：严格复现官方离线构建命令，不额外追加 CMake 参数。
- 原 `validation/run_ddl_persistence_smoke.sh`：供隔离 GPU 数据库验证预导入后 DDL、首次查询、进程重启、删除/插入，以及 `lib=vsag`。
- 最终硬门槛、显存和 3.0×/1.5× 满分线只认官方同轮配对评测。本地没有这些实测时，不填入“已通过”或虚构得分。
