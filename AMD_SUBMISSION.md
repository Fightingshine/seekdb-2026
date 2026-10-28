# AMD 赛题候选交付与提测

日期：2026-10-28。独立目录：seekdb-amd；分支：amd-cagra-submit。

**本轮状态：优化代码与材料已写完，但按要求没有运行测试，也没有编译、启动数据库、跑GPU基准或提交评测。功能正确性、Recall、构建加速和得分均未验证。**

## 1. 基线与提交版本

- 官方基线：zihaomu/seekdb。
- 冻结Tag：amd-cagra-contest-baseline-v1。
- 冻结commit：08c76418a8e1fef3c1aae83010658ff56a4faa57。
- 独立分支：amd-cagra-submit。已保留完整Git历史，未修改队友的seekdb工作区。
- 实现说明：docs/gpu-vector-index-hipvs-cuvs/contest/IMPLEMENTATION.md。
- 待填写的实验报告：docs/gpu-vector-index-hipvs-cuvs/contest/BENCHMARK_REPORT.md。
- 验证状态：docs/gpu-vector-index-hipvs-cuvs/contest/validation-status.json。

**提测时使用包含本候选改动的新完整40位SHA，以 git rev-parse HEAD 输出及远端分支为准。冻结基线SHA只用于祖先检查，不能代替候选版本。当前工作目录的origin指向私有仓库Fightingshine/seekdb-2026，独立分支为amd-cagra-submit；未执行官方提测。**

## 2. 已实现的改动

1. 同步大栈GPU执行器，复用32MiB pthread，不逐查询创建线程。
2. 索引级查询显存与搜索参数复用；显式同流H2D/搜索/D2H及返回前同步。
3. 对适中连续输入尝试注册现有主机页，减少pageable传输成本；不改FP32数据。
4. 完整初始化DLPack，处理形状/溢出/设备、无效ID和有限距离；清除旧工作区行号，防止复用旧结果。
5. 修正批量注册的完整缓冲及计数、CPU接受后再写GPU缓冲、分配失败后的整库GPU失效状态。
6. 批量距离直接写入调用方缓冲，减少中间数组和复制。
7. 桥接库随本次源码自动构建并使用独立SONAME，防止误加载基线旧桥接库。
8. 保留原有CPU路径、过滤/增量回退策略和默认CAGRA参数；回退原因明确记录，不伪装GPU成功。

这些是代码设计与静态审阅结果，不是已测出的性能提升；不预设2.0x或20分。

## 3. 提交与提测版本

在Windows PowerShell中，进入本候选目录：

```powershell
Set-Location 'E:\Documents\GitHub\obobob\seekdb-amd'
git status --short
git diff --check
git merge-base --is-ancestor 08c76418a8e1fef3c1aae83010658ff56a4faa57 HEAD
# 确认只有本AMD候选的改动后加入：
git add .gitignore cmake/HipvsBridge.cmake src/oblib/lib/CMakeLists.txt src/oblib/oblib_header_inventory.bzl src/oblib/lib/vector/ob_vsag_adaptor.cpp src/oblib/lib/vector/cuvs_worker.h tools/hipvs_bridge/build.sh tools/hipvs_bridge/seekdb_cuvs_bridge.c tools/hipvs_bridge/seekdb_cuvs_bridge.h docs/gpu-vector-index-hipvs-cuvs AMD_SUBMISSION.md
git commit -m 'perf(amd): reuse CAGRA worker and index-scoped GPU resources'
# origin已配置为私有参赛仓库；不要把token写入URL。
git push -u origin amd-cagra-submit
git rev-parse HEAD
```

在赛事平台选择这个私有仓库、amd-cagra-submit分支、最后输出的新完整SHA。不要强制推送，不覆盖队友的2026-competition分支。不要修改其他工作区的remote；本候选的origin与公开contest-base相互独立。

## 4. 云端构建（脚本仅提供，本轮未运行）

使用比赛指定的Radeon/hipVS开发镜像及原有依赖，不从这里自动更换SDK或安装新驱动。GPU模式的CMake默认从当前源码编译桥接库：

```bash
export HIPVS_ROOT=/opt/hipvs
export ROCM_ROOT=/opt/rocm
# JOBS按实际CPU与内存配额调整；默认4。
bash docs/gpu-vector-index-hipvs-cuvs/contest/build_candidate.sh
```

脚本不启动服务、不运行SQL或测试。若镜像没有初始化seekdb构建依赖，应先按比赛环境说明准备；脚本不自动下载替代SDK。新增CMake模块检测缺失依赖时明确报错。实际桥接产物为build_release/hipvs_bridge/libseekdb_cuvs_bridge_candidate.so，日志默认在被Git忽略的.amd-artifacts/。

保留SEEKDB_BUILD_CUVS_BRIDGE_FROM_SOURCE=OFF仅供显式外部桥接库开发；本候选默认ON。评测时不能用预编译seekdb或旧基线桥接库替代候选源码构建。

## 5. 后续主动验证入口（均未运行）

- 纯CPU执行器检查：bash docs/gpu-vector-index-hipvs-cuvs/contest/run_worker_contract.sh。
- GPU功能、过滤/删除/增量、批量ANN等：原有docs/gpu-vector-index-hipvs-cuvs/validation/run_gpu_smoke.sh，参数见原README；使用候选桥接库和独立临时数据目录。
- 原CPU向量测试与vector_index_cuvs_ddl回归：按仓库原有测试方式执行。
- 官方冷启动性能与Recall：由比赛平台按冻结基线与候选同轮对照。包括第一条固定查询，不能只报bridge_ms。

不会把这些命令列为“已通过”。如果你按当前要求直接提测，应先看源码编译反馈，再看硬门槛；任何一项硬门槛失败都不能按优化假设推测分数。

## 6. 提测前最后检查

- [ ] 新提交是冻结commit的后代，且确实包含全部新增头文件/CMake模块。
- [ ] 平台仓库权限和分支配置正确，完整SHA来自你的新提交。
- [ ] 候选桥接库从当前源码编译，不是LD_PRELOAD或同名旧库。
- [ ] 不提交.amd-artifacts、编译产物、模型、数据库、日志或凭据。
- [ ] 性能报告保留待评测状态，不填入参考Notebook的12.65x查询数据。
- [ ] 提测后保留真实编译日志、硬门槛、Recall/QPS和评分反馈，再决定下一轮优化。
