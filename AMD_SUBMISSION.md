# AMD V5 当前交付入口

本分支是 2026-10-29 的组合优化第二轮候选，新增受保护线程栈兼容修复，完整 SQL GPU profiler 已在开发环境跑通。当前设计、复现方式与验证结论见：

- `docs/gpu-vector-index-hipvs-cuvs/contest/COMBINED_ITERATION2_V5.md`
- `docs/gpu-vector-index-hipvs-cuvs/contest/VALIDATION_V5_COMBINED_ITER2.json`

旧提交 `cebc741ac2ee3c1fc382ee6f3acb72a932c2a67d` 保留为回退点；
队友来源为 `38d3ad3a43591e45cb6a46eed2b3342b049aa560`。
未改变固定输入、SQL、外部 FP32 语义、CPU `lib=vsag` 接口或 hipVS SDK。
本次不操作赛事提测平台，不包含凭据、SSH 信息、输入数据和编译产物。

---

## 之前版本的历史说明（不代表本分支当前参数和成绩）

# AMD 参赛交付：V5 本地候选

> 2026-10-29 第二轮本地迭代：本轮交付分支为 `amd-cagra-opt-v5-iter2`，按参赛者要求提交并推送；正式提测由参赛者自行发起。保留的 SDK 调度优化完成三组 250K 完整 SQL 自测，构建约 1.07×～1.14×，查询约 1.86×～2.06×；新增普通/ASan 检查均为 23/23。详见 `docs/gpu-vector-index-hipvs-cuvs/contest/ITERATION2_REPORT_V5.md`。此前已推送的 `amd-cagra-submit-v5` 和 SHA `138b39a29bc2c5fd0681c211d7be15f0c97e9430` 不变。

本目录在 V5 冻结 SHA `634888d9b037153fa143d2c913ba4b25503e1d62` 上开发；本轮交付分支为 `amd-cagra-opt-v5-iter2`，父版本来自 `amd-cagra-submit-v5`。
旧分支 `amd-cagra-submit` 的 V1 提交不是本次交付，不得拿其 SHA 提测。

## 父版本验证记录（2026-10-29 凌晨，138b39a）

- V5 适配、同步工作线程复用、GPU 查询缓冲复用和紧凑快照实现已完成；质量参数保持 V5 不变。
- 本地普通契约检查 18/18、ASan/UBSan 检查 18/18 通过。
- 云端 Radeon `gfx1100` / ROCm 7.2.4 上，bridge 真实编译、V5 seekdb 基线全量编译和候选补丁增量编译成功。候选独立干净全量编译尚未执行。
- 10K 完整 SQL/CPU/DML/重启回归，以及 250K×128、250K×256 两组合成 FP32 完整 SQL 测试已完成。
- 250K 两组查询加速几何平均约为 1.92× / 1.83×；构建加首次查询耗时反而增加 4.44% / 5.44%。没有以小规模结果代替大规模构建结果。
- 合成数据自测不等于官方 SIFT/Hidden 成绩；正式提测由参赛者在平台自行发起，本轮只推送独立分支。
- 真实结果及范围限制见 `docs/gpu-vector-index-hipvs-cuvs/contest/BENCHMARK_REPORT_V5.md`；脱敏结构化结果见同目录 `VALIDATION_V5_20261029.json`。

## 构建

使用组织方冻结依赖和离线镜像，在仓库根目录执行：

```bash
HIPVS_ROOT=/opt/hipvs ROCM_ROOT=/opt/rocm \
  tools/hipvs_bridge/build.sh /absolute/output/libseekdb_cuvs_bridge.so

cmake -S . -B build_release -G "Unix Makefiles" \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DOB_ENABLE_UNITY=ON \
  -DOB_USE_LLD=ON \
  -DOB_BUILD_CUVS=ON \
  -DOB_BUILD_CUVS_TRACE=OFF \
  -DCUVS_BRIDGE_LIB=/absolute/output/libseekdb_cuvs_bridge.so
cmake --build build_release --target seekdb
```

封装脚本为 `docs/gpu-vector-index-hipvs-cuvs/contest/build_v5.sh`。不得从旧 V1 文档拷贝其他参数。
不新增联网依赖；不替换冻结 hipVS、`deps/3rd` 或 Rust vendor。

## 验证入口

无 GPU 的 Linux/WSL 开发检查：

```bash
python3 tools/hipvs_bridge/tests/run_local_checks.py --output /absolute/local-checks
python3 tools/hipvs_bridge/tests/run_local_checks.py --sanitize --output /absolute/local-checks-asan
```

有实际 Radeon/ROCm 后，分别编译冻结 V5 与本候选的动态库，先执行：

```bash
python3 tools/hipvs_bridge/tests/validate_gpu.py \
  --baseline /absolute/baseline/libseekdb_cuvs_bridge.so \
  --candidate /absolute/candidate/libseekdb_cuvs_bridge.so \
  --report /absolute/results/bridge-comparison.json
```

可用 `--base-npy` 和 `--queries-npy` 指定原始 FP32 测试矩阵。该程序只生成桥接层诊断数据，不能代替 seekdb SQL、GPU profiler、资源峰值或正式成绩。
完整数据库重启/持久化与 CPU SQL 回归使用既有 `docs/gpu-vector-index-hipvs-cuvs/validation/run_ddl_persistence_smoke.sh`，先满足该脚本要求的隔离容器、数据、日志和 trace 环境。

## 提测前清单

1. 使用私有 GitHub 仓库；将候选提交到独立 V5 分支，确认待提测 commit 是冻结基线的后代。
2. 保留旧分支，不强推覆盖；本轮分支名称是 `amd-cagra-opt-v5-iter2`，保留原 `amd-cagra-submit-v5` 不变。
3. 用官方固定命令完成真实源码编译，检查生成 `build_release/src/observer/seekdb` 和 bridge 动态库。
4. 本次已完成实际 GPU、快照重载、SQL/CPU 功能回归；构建加速尚未实现，按报告如实判断是否提测。
5. 在赛事平台填入仓库地址、实际分支与完整 SHA，核对评测回传 SHA。
6. 平台规定的带只读 Fine-grained token 的 HTTPS 仓库地址只在赛事平台登记；token 权限限制到本仓库 `Contents: Read-only`。不要写入源码、Git remote、提交记录或聊天。

详细设计见 `docs/gpu-vector-index-hipvs-cuvs/contest/IMPLEMENTATION_V5.md`。
