# 第六届OceanBase数据库大赛决赛学习报告

> **团队**：西南大学软件工程专业大三学生团队（obobob）｜ **参考源码**：`seekdb v1.4.1.0`（`2026-competition-final`分支）

---

## 写在前面：我们学过什么，又带着什么问题读了这些资料

我们是西南大学软件工程专业的大三三人团队。之前在《数据库原理及应用》课上，我们学过传统关系数据库的基础知识：B+树索引和页式存储、SQL解析与查询优化、两阶段锁协议、ANSI SQL四个隔离级别，以及基于预写日志的故障恢复。这些内容够用来理解一般的单机关系数据库，但到了决赛阶段，要看懂`seekdb`怎么同时做高并发写入、高维向量混合检索和多模态AI派生列，光靠课本里的知识就不够了。

按比赛给出的数据库内核、向量数据库与混合检索、多模态AI派生列三个方向，我们挑了17篇经典和前沿论文、11份开源向量库及引擎官方文档来读。同时我们把`seekdb v1.4.1.0`在本地编译运行起来，一边翻源码一边做小实验验证自己的理解。

下面分三章记录我们的学习过程：每一节都从之前课上学过的知识说起，再讲遇到什么问题、读了哪篇论文或博客、学到了什么新机制，以及对照`seekdb`源码和实验得出的看法。

---

## 第一章 数据库内核：从课堂上的传统关系库走到seekdb

### 1.1 存储与持久化：从原地更新B+树到LSM-Tree，再到单机seekdb的取舍

我们之前在《数据库原理及应用》里学的是原地更新的B+树：每次插入或修改，先沿着树高找到对应叶子页，在内存缓冲池里直接改写，脏页之后再按刷盘策略写回磁盘。这种结构点查稳定，但高频随机写入仍会引发频繁页分裂和大量随机刷盘I/O。为了理解现代数据库如何处理随机写瓶颈，我们读了O'Neil等人的LSM-Tree论文[1]。论文的做法是：放弃原地改叶子页，系统先将恢复记录顺序写入日志文件，再把索引项按键插入内存中的有序树$C_0$；$C_0$达到容量阈值后，后台按键范围将一批索引项与磁盘上的有序树$C_1,\dots,C_K$做滚动归并，把分散的磁盘更新合并为顺序批量I/O（图1）。读完后我们把LSM-Tree的原理理解透彻了：它的总写入量并没有减少，只是把前台的随机写压力挪到了后台归并带宽和多层查找的读放大上。相邻层级的容量比例定得不好，后台归并I/O就会失控。

![图1 LSM-Tree两组件内存树与磁盘树滚动归并架构（图源：O'Neil等，1996）](images/fig_01_lsm_tree.png)

顺着LSM-Tree的思路，我们接着读了OceanBase的VLDB 2022论文[2]，再对照翻看`seekdb v1.4.1.0`的存储代码。两者都采用可变活跃MemTable、不可变转储Mini SSTable和不可变基线Major SSTable的三层存储结构：新写入先进入可变的活跃MemTable，冻结后再转储为不可变的Mini SSTable，后台合并读取已有SSTable并生成新的SSTable。在单机环境下，`seekdb`和分布式OceanBase有两处区别：

1. **单机大合并会直接挤压前台写入**：在OceanBase论文[2]里，分布式集群靠多副本轮转合并，可以把业务流量切到没在合并的副本上，压低吞吐波动。`seekdb`是单机单副本，合并和前台读写共用同一套磁盘I/O和内存分配器。我们在本地编译的`seekdb`上做了一次测试：往1.5万行带向量索引的表里造1万行脏更新，再触发`MAJOR FREEZE`。如果只看十几秒的平均读QPS，看不出太大波动；按每秒拆开看，在合并重写宏块的那4秒里，前台写吞吐掉了近七成，同一时间还冒出十多倍的瞬时读延迟毛刺。所以单机部署LSM-Tree数据库不能直接照搬分布式那套经验，大合并得配上I/O限流和低峰调度窗口。
2. **裁剪了原生列存，改靠微块内列编码折中**：分布式OceanBase提供原生列存（`WITH COLUMN GROUP`），但我们在`seekdb`的`ob_store_format.h`源码里看到，`seekdb v1.4.1.0`裁掉了原生列存，只保留微块内按列编码的行存（`ENCODING_ROW_STORE`），本地建列存表也会直接报语法错误。单机引擎靠微块内的字典、游程、差值和前缀压缩配合延迟解码，不必单独维护列存引擎，能够兼顾点查与扫描性能。

---

### 1.2 SQL执行与单机轻量化重构：为什么数据走LSM-Tree、元数据却换回B+树

我们理解了数据的存储方式之后，接下来学习一条SQL进入数据库后的执行过程。我们在《数据库原理及应用》里学过关系数据库的四个执行步骤：词法语法解析、逻辑改写与代价优化、生成物理执行计划和算子拉取数据。拿2.4节实测中5万行表`vec_50k`上的带过滤向量查询`WHERE cat<1 ... LIMIT 10`串一遍这四个阶段：引擎先解析出范围谓词`cat<1`、距离排序和`LIMIT 10`，计划缓存会把它参数化为模板`WHERE cat<?`；优化器结合表统计信息估算命中行数约500行（1%选择率），再在主表扫描与二级索引`idx_cat`之间比代价；清理计划缓存后，生成的计划走`VECTOR INDEX ADAPTIVE SCAN(PRE-FILTER)`，执行器直接从二级索引`vec_50k(idx_cat)`按范围`(NULL,MAX)`至`(1,MIN)`取出500行再算精确距离，平均耗时**2.34 ms**；如果之前跑过`cat<50`（命中25,000行）且未清缓存，查询会复用缓存的宽范围模板，退回主表`vec_50k`全范围`(MIN;MAX)`扫描后再在执行期翻转重排，平均耗时涨到**7.22 ms**（详见2.4节与图7a）。

对照这四个步骤阅读`seekdb v1.4.1.0`的源码后，我们发现它在OceanBase 4.3.5.3的基础上保留了代价优化器、DAS数据访问和向量化批执行，同时面向单机和嵌入式场景做了多项精简和重写。表1汇总了这些主要改动。

**表1 分布式OceanBase与单机`seekdb v1.4.1.0`的核心内核取舍对照**

| 子系统 | 分布式OceanBase[2] | 单机`seekdb v1.4.1.0`的重构与设计意图 |
| :--- | :--- | :--- |
| **路由、授时与日志** | OBProxy、跨机执行计划、Paxos多数派、GTS与2PC | 裁掉多机路由与2PC，改为单机本地授时，单日志流直写本地PALF，缩短写路径 |
| **本地元数据存储** | 分布式RootService+SLOG+多租户系统表 | 移除SLOG与SQLite，改用自研Rust CoW B+树引擎`rust/kv`（双校验和根页+组提交）持久化Tablet与日志元数据 |
| **PL引擎与运行时** | LLVM JIT编译+租户级内存池 | 去掉LLVM JIT，改用纯AST解释器`ObPLInterpreter`；内置jemalloc，用`memory_budget`和`vector_memory_limit`控内存 |
| **Rust模块与存储** | C++主体+行存/原生列存 | 引入`sql-nio`、`zlib-rs`、`http-client`、`vector-kernels`等Rust模块；裁剪原生列存，保留微块编码行存 |

阅读这部分源码时，我们注意到两处设计取舍。一是**数据面和元数据面选了两种不同的树结构**：数据面写入量大，用LSM-Tree换写入吞吐；单机元数据只有几MB到几十MB，点查和原子根切换频繁，对尾延迟敏感，所以`seekdb`用Rust写了一套写时复制B+树，靠双校验和根页原子切换省掉了元数据日志重放，也不会被数据面大合并拖慢。二是**不同算子用了不一样的向量化批大小**：我们在本地用`EXPLAIN`看执行计划时发现，全表扫描和自适应扫描用`rowset=256`摊薄函数调用开销、把SIMD吃满；纯近似向量索引扫描和`LIMIT 1`探针只用`rowset=16`，因为近似Top-K回表行数少，小批次能少分配无用的列缓冲。

---

### 1.3 索引结构：从单表B+树二级索引到堆表与领域辅助表

我们在课堂上学过，二级索引把索引列和主键值单独存成一棵B+树，查到主键后再回主表拿整行。读了`seekdb`源码之后我们发现，普通二级索引、全文倒排索引和向量索引在底层都统一做成带独立Tablet的内部辅助表。我们理解了这层映射关系后，就能看懂`seekdb`里的多项建表规则。

以`ORGANIZATION HEAP`堆组织表为例。`seekdb`默认建索引组织表，无显式主键时自动加一个隐藏自增列`__pk_increment`；建表时加上`ORGANIZATION HEAP`，哪怕声明了显式主键，内核依然保留这个隐藏自增列。这个设计直接影响两块功能：第一，异步HNSW向量索引和内置混合检索都要求建在带隐藏自增列的表或堆表上；第二，全文倒排索引建表逻辑（`ob_fts_index_builder_util.cpp`）会根据主键形态裁剪辅表，普通显式主键表要维护4张全文辅助表来做主键和内部`doc_id`的双向映射，而堆表或无主键表直接拿隐藏自增列当`doc_id`，辅表减半成2张，前台写放大少了一大截。在内存索引这一层，活跃MemTable同时维护B-Tree主索引和哈希索引，分别用来做范围扫描和等值点查。

---

### 1.4 事务与并发控制：从课本两阶段锁走到快照隔离与MVCC

我们在课堂里学并发控制时，重点是两阶段锁和ANSI SQL-92按脏读、不可重复读、幻读划分的四个隔离级别。读完Berenson等人在SIGMOD 1995发表的批判论文[3]，以及后续Adya的依赖图理论[4]和Cahill等人的可串行化快照隔离论文[5]后，我们发现课本那套定义并不适用于现代数据库常用的**MVCC和快照隔离**。

在快照隔离下，每个事务只读自己开始时刻的一致性快照，读写互不阻塞，不会出现脏读、模糊读和严格幻读，但允许**项级写偏斜A5B**。两个并发事务读到同一份快照，各自检查业务约束通过，再修改互不重叠的两行并双双提交，合起来就打破了约束。基于锁的可重复读禁止写偏斜却允许严格幻读，和快照隔离互不包含（表2）。直到Cahill等人[5]在快照隔离上追踪读写反依赖环，才在不加读锁阻塞的前提下做到可串行化SSI。

**表2 传统封锁协议与快照隔离的并发异常对照（整理自Berenson 1995[3]Table 4）**

| 隔离级别 | P0脏写 | P1脏读 | P4丢失更新 | P2模糊读 | P3幻读（广义） | A5A读偏斜 | A5B写偏斜 |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Read Uncommitted** | 禁止 | 允许 | 允许 | 允许 | 允许 | 允许 | 允许 |
| **Read Committed** | 禁止 | 禁止 | 允许 | 允许 | 允许 | 允许 | 允许 |
| **Locking Repeatable Read** | 禁止 | 禁止 | 禁止 | 禁止 | 允许（含严格A3） | 禁止 | **禁止** |
| **Snapshot Isolation** | 禁止 | 禁止 | 禁止 | 禁止 | **有时允许**（禁A3，允许谓词写偏斜） | 禁止 | **允许** |
| **Serializable** | 禁止 | 禁止 | 禁止 | 禁止 | 禁止 | 禁止 | 禁止 |

顺着这套理论去看`seekdb v1.4.1.0`的MVCC代码（图2），内存里每行由`ObMvccRow`挂着一条倒序版本链`ObMvccTransNode`，读路径会先跳过还没写完的节点。碰到没有回填提交版本号的节点时，读路径带着`tx_id`调用`ObTxTable::lock_for_read()`，按顺序查`mini_cache`、`kv_cache`、`tx_ctx_table_`和持久化`tx_data_table_`这四级结构来确认事务状态：还在跑的未决事务会在`tx_ctx_table_`里命中，直接返回活跃态，不回填版本号；如果在缓存或持久化表里查到了`COMMIT`或`ABORT`终态，就按`F_DELAYED_CLEANOUT`标记懒回填提交版本号；连持久化表都没查到的话，再按`recycled_scn`校验或者重试。

![图2 seekdb v1.4.1.0内存MVCC行版本链与四级事务终态反查数据流](images/fig_02a_mvcc_lookup.png)

我们在本地编译的`seekdb`上跑了四组双会话并发测试，结果和之前用MySQL InnoDB时的习惯有三处不同：

1. **默认隔离级别是`READ-COMMITTED`**：实测`SELECT @@transaction_isolation`返回`READ-COMMITTED`，沿袭了OceanBase默认行为，不同于InnoDB默认的`REPEATABLE-READ`。在默认`READ COMMITTED`下，两个事务并发改同一行，后执行的条件更新（如`WHERE id=1 AND ver=1`）会看到最新已提交值，返回受影响行数`0`，不抛冲突异常。
2. **显式切到`REPEATABLE READ`就是快照隔离，写冲突只回滚单句**：两个`REPEATABLE READ`会话同时读两张账户总余额再各自扣款，两边都能成功提交，总余额跌破下限，复现了项级写偏斜A5B现象。两个快照隔离事务改同一行时，后写一方在`mvcc_write()`碰到更新的提交版本会报`code=6235`。内核在这里采用`ObTxCleanPolicy::KEEP`**语句级回滚**，即只撤回出错的那一条语句，不中止整个事务。业务代码如果抓到`6235`后没有主动`ROLLBACK`，直接继续`COMMIT`，前面执行成功的语句就会单独生效，把跨语句的业务逻辑搞乱。
3. **存储层没有独立的共享行锁**：我们在源码里看到行锁模式只有无锁和写锁。实测MySQL 8.0的`FOR SHARE`报语法不支持，双会话并发执行`LOCK IN SHARE MODE`会互相阻塞直到锁超时（`code=1205`），说明底层已升级为排他行锁。而且即便底层支持共享锁，跨几十上百毫秒外部AI调用在事务里持行锁也会堵死前台写，所以第三章必须把AI推理完全移出数据库事务。

---

### 1.5 日志与故障恢复：从ARIES原理到不可变SSTable与日志截断依赖

我们在课堂上学故障恢复时以Mohan等人的ARIES算法[6]为主：面对原地更新的数据页，依赖WAL预写日志、模糊检查点、脏页表和补偿日志CLR，重启时先重放日志把页恢复到崩溃瞬间，再把未提交事务逐条撤销。

读完ARIES再对照`seekdb`，我们发现它的磁盘层是不可变SSTable，不会把未提交修改原地盖写到旧数据页，恢复流程因此简化了不少。重启回放完本地PALF日志后，改过数据却没有提交记录的未决事务，会由内核通过`takeover_from_replay`接管并中止，中止结果写进`TxDataTable`持久化。内核还会把`TxDataTable`的恢复位点算进检查点里，保证中止状态落盘前对应的日志不会被回收。即便未提交脏行在崩溃前已被`MINOR FREEZE`刷进不可变Mini SSTable，重启读取时查`TxDataTable`照样能过滤干净。

读完恢复流程后，我们重点看了**检查点推进和物理日志截断之间的依赖关系**（图3）。`seekdb`由两路独立的定时任务各自触发刷盘：平时起主导作用的是每60秒巡检一次的`ObAdvanceCkptTask`，距上次检查点推进超过10分钟（`_advance_checkpoint_interval`）就定期刷盘；如果关掉定期推进或者刷盘停滞，每2秒跑一次的`ObCheckClogDiskUsageTask`会在日志盘占到30%且停滞约33分钟时兜底强制刷盘。每5秒执行一次的`ObCheckpointTask`负责汇总刷盘结果（包含`TxDataTable`位点）更新`clog_base_lsn`，再取`clog_base_lsn`和`cs_min_dep_lsn`里较小的一个，调用`PalfHandleImpl::set_base_lsn()`截断物理PALF日志。后面的`cs_min_dep_lsn`是异步向量索引背后Change Stream上报的最小消费依赖位点。**图3画出的是`cs_min_dep_lsn`小于`clog_base_lsn`的情况：如果异步消费者卡死，或者把慢速外部AI调用塞进Change Stream消费线程，哪怕检查点照常推进，滞留区里的物理日志也一直回收不掉，最后会把日志盘写满、把整个库拖停**。

![图3 seekdb v1.4.1.0检查点双路触发机制与PALF物理日志截断](images/fig_02b_ckpt_palf.png)

我们在本地跑了两次`kill -9`实测来核对恢复行为：第一次把未提交修改转储进Mini SSTable后强杀进程，重启不到2秒完成回放，已提交行完好且未提交行零泄漏；第二次在5万行异步HNSW表上追加2,000行增量向量和100行未提交行后强杀，同样不到2秒恢复全部5.2万已提交行、0未提交泄漏，首次向量查询惰性重载内存HNSW图耗时约440 ms，重载完直接恢复崩前96.6%的召回率。

---

### 1.6 面向AI Agent的表级沙箱：FORK TABLE与MERGE TABLE

读`seekdb v1.4.1.0`源码时，我们还学习了面向AI Agent多分支试错的`FORK TABLE`和`MERGE TABLE`。结合源码阅读和实机测试，我们弄清了这两个功能的实现思路：执行`FORK TABLE`时，对带异步向量索引的表，内核先短暂加锁追平Change Stream并记下统一快照版本，落在该快照之前的历史SSTable直接复用底层2 MB宏块的元数据、不用拷贝数据，只对跨快照的活跃数据按行重写，内存向量图延迟到查询时加载，几千行的表几十毫秒就能克隆完成。`MERGE TABLE`则要求表必须有显式主键，且目前只把分支差异改写成`INSERT`和`UPDATE`合回主表，不会生成`DELETE`语句传播分支里删掉的行。因此，做分支合并时如果需要同步分支中的删除操作，必须由上层逻辑额外处理。

---

## 第二章 向量数据库与混合检索：从精确匹配走到高维近似检索

### 2.1 向量空间、量化压缩与相似度度量

传统关系数据库按`=`、`>`或倒排关键词做精确筛选，碰上意思相近但字面不同的文本和图片就搜不出来。向量数据库的做法是用Embedding模型把文本、图片转成高维浮点向量，再按空间距离衡量语义接近程度。

向量维度拉高之后，内存和访存带宽的压力迅速增大：一条$d$维`float32`向量占$4d$字节，几百万条光原始数据就要几十GB内存。各家引擎因此引入了量化压缩，`float16`降到$2d$字节，标量量化`SQ8`压到约$d$字节，1-bit二值量化缩到$\lceil d/8 \rceil$字节。读完高建阳、龙承团队的RaBitQ系列论文[7][8]，我们理清了普通1-bit二值量化和带理论误差界量化的差别：普通二值量化（如`seekdb`的`HNSW_BQ`和`pgvector`的`bit`）直接按符号截断，丢掉大量距离信息，查询必须高倍率过采样再回读全精度向量重排；RaBitQ先对向量做随机正交旋转，再在1-bit码外附带少量范数和投影修正标量，多花一点额外空间就能拿到无偏的距离估计，后续工作[8]还把这套方法推广到了多比特量化。我们也测了单列和索引的维度上限：`seekdb`单列最高支持16,000维，HNSW索引最高4,096维；对比`pgvector v0.8.7`[9]同精度`float32`索引2,000维的上限（半精度`halfvec`为4,000维），`seekdb`在高维支持上更宽裕。

距离计算常用欧氏距离$L_2$、余弦距离和内积。只要向量全部做过单位$L_2$归一化（$\|a\|_2 = \|b\|_2 = 1$），平方欧氏距离、余弦距离和负内积严格单调等价：

$$\|a - b\|_2^2 = 2 - 2\langle a, b \rangle = 2 \cdot d_{\cos}(a, b)$$

单路查Top-K选哪种度量排序都一致。但跨路融合打分时有两个细节容易出错：`seekdb`的`l2_distance`开了根号，对平方距离做的是非线性变换；存储层也不强制校验写入向量是否归一化。拿未归一化或开方后的距离和别的分数直接相加，权重会变形。除了单向量检索，把长文档硬压成一条向量容易丢细节，所以ColBERT这类多向量检索改用多条Token向量配合`MaxSim`来打分；OceanBase团队的StreamPLAID论文[10]通过单调半径分层划分，把多向量索引的增量更新压到了均摊常数复杂度，目前`seekdb v1.4.1.0`还未内置。

---

### 2.2 精确检索与近似索引：HNSW、DiskANN、IVF-PQ与seekdb异步双层图

有了向量和距离公式，最直接的办法是全表精确扫描一遍，召回率100%，但数据量变大后耗时线性上涨。为了降低高维向量的检索耗时，我们查阅了向量索引的相关论文和Faiss官方文档[11][12][13]，整理出三类常用的近似最近邻索引：

- **内存图索引HNSW[11]**：思路类似跳表（图4），节点按概率分布进入多层近邻图，查询先在稀疏高层做长距离跳转缩小范围，再到最底层精细收敛。在存在聚类结构的数据分布、合适建图参数和给定目标召回率下，搜索开销通常呈近似对数增长；实际访问节点数同时受数据分布与目标召回率影响（如2.3节白噪声对照里召回率明显下滑），代价是图邻接表加全精度向量副本占内存多。
- **磁盘图索引DiskANN[12]**：十亿级向量放不下内存时，只把压缩后的PQ编码留在内存粗筛，全精度向量和低直径Vamana图紧凑排布在SSD上，靠少量磁盘随机读保住高召回。
- **倒排量化索引IVF-PQ[13]**：先聚类分桶，查询只扫最近的几个桶，桶内用乘积量化编码近似算距离。内存最省，纯量化精度有限，通常要配全精度重排。

![图4 HNSW分层小世界图高层跳转与底层精细搜索示意（图源：Malkov与Yashunin，2020）](images/fig_04_hnsw_layers.png)

翻看`seekdb v1.4.1.0`源码，我们发现它封装了蚂蚁开源向量库VSAG[14]与内核自研路径，实际支持`HNSW`、`HNSW_SQ`、`HNSW_BQ`、`IVF`族和稀疏倒排`SINDI`（独立VSAG里的`HGRAPH`、`SQ4`等当前版本还没接入）。

看`seekdb`的向量索引代码时，我们重点研究了它的**异步两级HNSW流水线**。内存HNSW如果在前台事务里边写数据边改图，并发写和查询抢锁会拉高尾延迟。`seekdb`把改图挪到了后台：前台只写主表和日志，Change Stream感知到日志落盘后唤醒后台线程，异步写入增量图`incr_data_`，定期再和存量快照图`snap_data_`合并。查询时把`ef_search`分别完整传给增量图和快照图各自搜索，再去重归并。业务需要刚写入的向量立即可见时，调用`DBMS_INDEX_MANAGER.REFRESH()`同步追平即可。

阅读双层图源码时，我们还发现了两处实现缺陷：`HNSW_BQ`专用的双层图结果合并函数在跳过重复向量ID时，循环下标和结果计数没对上，会丢掉后面的快照候选；Change Stream消费向量列时，如果遇到非向量列局部更新或空值，不能草率抛错中断批次，否则会按1.5节的依赖链把`cs_min_dep_lsn`卡死、撑满PALF日志盘。我们在本地编译的版本上测试了这两处改动，直观看到向量索引和底层日志流在内核里是直接挂钩的。

---

### 2.3 Recall、QPS与P99的权衡关系：从原理到实机观察

向量检索里最常碰到的取舍，集中在召回率`Recall`、吞吐量`QPS`和尾延迟`P99`这三个指标之间：调大搜索队列`ef_search`，图里访问的节点变多，召回率往100%靠拢，单次距离计算量跟着上涨，吞吐掉下来、尾延迟抬高；改用量化能省内存和带宽，但精度下降后，又要在查询期拉大重排倍数`refine_k`把召回补回来。

为了观察这几个指标的实际表现，我们在本地编译的`seekdb`上建了一张**50,000行×512维**的合成聚类向量表（纯向量约98 MiB，大于CPU L3缓存，统一用位精确浮点文本传查询向量），对比精确全扫、FP32 HNSW、`HNSW_SQ`、`HNSW_BQ`和白噪声对照组，结果见图5。图5中的`Recall@10`以同一度量（$L_2$）下精确全表扫描得到的前10个近邻为真值，每次查询按“命中的真近邻数÷10”计分，再对1,000条查询取平均。这组固定5万行规模的实验用来观察不同索引和参数在召回率、延迟与并发吞吐之间的取舍，不直接测量耗时随数据规模$N$的变化趋势（如果要验证对数增长，需要固定目标`Recall@10`并改变$N$，分别统计所需`ef_search`和平均访问节点数）。我们在实验中发现了四个现象：

![图5 自编译seekdb v1.4.1.0 50,000×512维合成基准实测：Recall-延迟前沿（a）、多连接持续QPS与3轮离散点（b）及并发P99延迟（c）](images/fig_03_highdim_bench.png)

1. **建立FP32 HNSW后，查询平均延迟从33.9 ms降到了0.56 ms**：无索引精确全表扫描平均耗时**33.9 ms**（Recall 100%，1,000次查询）。建立FP32 HNSW后，`ef_search=64`下平均延迟降到**0.56 ms**（快约60倍，单连接P99约0.89 ms），召回率保持在**96.6%**；多连接并发下4并发吞吐达**5,597 QPS**（P99延迟1.47 ms），8至12并发维持在5,169至5,302 QPS、P99升至3.51至5.81 ms（图5b–c）。继续把`ef_search`提高到128和256，召回率升到99.6%至99.97%，单连接平均延迟升到0.72至0.86 ms。
2. **把`ef_search`放大16倍，端到端查询耗时只增加了0.39 ms**：为了查明原因，我们在空表上单独测了一次512维（约4.5 KB）SQL字面量解析加客户端往返，耗时达到**0.239 ms**（图5a虚线基线），已经占到`ef=64`总耗时的四成多。这说明在高维短查询中，前端协议和文本解析本身占了较大比例的耗时。
3. **`HNSW_SQ`比FP32更快，而`HNSW_BQ`默认召回率不足20%，白噪声下HNSW召回率跌到了35%**：`HNSW_SQ`把每维压成1字节减少了访存带宽，平均延迟降到0.49至0.57 ms，召回率在93%至94%。无距离修正项的`HNSW_BQ`默认1倍重排时召回率不到20%，把`refine_k`调到16才升到75.2%，对应了2.1节RaBitQ论文指出的符号截断误差。在512维均匀白噪声上，即使`ef_search=256`，HNSW召回率也只有35%左右，说明高维空间里各个点的距离趋于接近后，近邻图很难靠局部跳步找到真正的最近邻。
4. **冷重启加载5.2万条512维向量图后，进程内存比空库净增346 MiB**：进程RSS从空库时的179 MiB涨到载表后的346 MiB，在线建图时冲到1,009 MiB，冷重启重新加载5.2万行图结构后稳定在525 MiB（比空库净增346 MiB，大概是纯原始向量体积的**3.4倍**），里面摊上了原始表数据、VSAG内存对齐副本、图邻接表、辅表和内存分配器开销。

---

### 2.4 过滤检索与混合检索：为什么加了WHERE之后向量索引会变慢

在阅读Filtered-DiskANN[15]、Qdrant的Filterable HNSW[16]、ACORN[17]以及Qdrant工程文章[18]时，我们看到这几篇资料讨论的都是同一个问题：向量检索常常需要结合类目、价格、时间等结构化过滤条件，或者结合关键词全文检索。这几篇资料也解释了过滤检索容易变慢的原因：HNSW靠几何近邻连边导航，标量过滤把大量节点挡掉后，图里连通路径被切断，遍历容易陷入局部死循环，或者为了凑够Top-K不断空转（图6）。

![图6 普通图过滤断连、ACORN查询期二跳扩展与Filterable HNSW建图补边对比（图源：Qdrant工程技术文章，2026）](images/fig_05_filtered_graph.png)

从这几篇论文和文章看，常见做法主要有两条：建图阶段按标签补边（Filtered-DiskANN和Filterable HNSW）只适合有限离散标签的等值或`OR`过滤，处理不了连续范围条件（如`price<100`）和任意多列组合；查询期二跳扩展（ACORN）对过滤条件通用，代价是建图膨胀明显。所以Qdrant[18]和`seekdb`在工程上都靠优化器按选择率动态切换路径。

我们翻看`seekdb`的自适应过滤源码（`ob_vector_index_util.cpp`、`ob_das_hnsw_scan_iter.cpp`），其切换规则如下：优化器估计满足标量条件的行数不超过20,000行（或大表选择率低于阈值）时，初始选**PRE-FILTER**（先过滤候选再精确重排）；否则选**POST-ITERATIVE-FILTER**（先在HNSW图上分轮迭代召回再过滤）。执行期迭代超过2轮且实际过滤比过严，执行器会运行时翻回精确重排，并把统计窗口写回计划缓存。

我们在5万行表（建普通B+树索引`idx_cat`）上测了50%到1%的过滤选择率（图7a），观察到两个现象：
- **选择率越严，B+树精确重排越快**：50%宽松过滤下，HNSW迭代过滤不到1 ms，领先B+树五十多倍；20%临界点（1万行）触发20,000行阈值切入精确重排（约23.2 ms），此时加索引提示强制先走HNSW只要1.16 ms；5%和1%严格过滤时，直接走B+树`idx_cat`取出候选精确算距离只需1.6至5.66 ms，召回100%，速度反超全表扫描三倍以上（前提是数据全驻内存，冷盘大表还要另算随机回表磁盘代价）。
- **Plan Cache参数化复用会拖慢严格范围查询**：起初没清计划缓存，连续跑`cat<50`、`cat<20`、`cat<10`、`cat<5`和`cat<1`，1%范围查询`cat<1`耗时7.22 ms，同样命中1%数据的等值查询`cat=0`却只要1.8 ms。排查发现，`seekdb`把所有`cat<K`折叠成了同一条参数化缓存计划`WHERE cat<?`，沿用了先前`cat<50`绑定的主表全扫结构，没走二级索引`idx_cat`。每档前显式执行`ALTER SYSTEM FLUSH PLAN CACHE`后，`cat<1`（2.34 ms）立刻和`cat=0`（2.46 ms）对齐。通过这次排查，我们看懂了优化器估算、计划缓存模板和执行器翻转三层叠加时的行为。

关键词全文加稠密向量的混合检索，靠BM25抓专有名词和字面词，靠向量捞同义改写。两路原始分值分布和量纲不同，不能直接相加。为了解决两路分数无法直接相加的问题，我们读了Cormack等人在SIGIR 2009提出的倒数排名融合算法RRF[19]，其计算公式如下：

$$\text{RRFscore}(d) = \sum_{r \in R} \frac{1}{k + r(d)}, \quad k = 60$$

RRF只用每条文档在各路里的排名$r(d)$，跳过分数归一化难题，常数$k=60$压住个别单路异常靠前的噪声。实际使用时通常只截前Top-$N$条，再按模态乘上权重。我们在本地`seekdb`建了一张5,000篇文档的堆表（带全文索引和128维HNSW），文档均分为500个细粒度概念，每个概念对应10篇相关文档：前5篇包含精确关键词`term_i`但向量噪声较大，后5篇改写为同义词`syn_i`但向量更贴近概念中心。测试集共200条查询，每条查询的真值集合$R_q$就是对应概念的这10篇文档，单次`Recall@10`按“返回的Top-10中命中$R_q$的篇数÷10”计算，图7b报告的是200条查询的平均值。以第1条查询（概念0，检索词`term_0 topic_0`，10篇相关文档为`doc_id` 1、501、…、4501）为例：单跑BM25找回全部5篇字面词文档、漏掉5篇同义文档，得5/10=50.0%；单跑HNSW找回全部5篇同义文档和1篇字面词文档，得6/10=60.0%；原生SQL RRF和内置`DBMS_HYBRID_SEARCH`两路各取Top-50按$k=60$融合后找回全部10篇，得10/10=100.0%。200条查询的平均结果见图7b–c：单跑BM25召回率50.0%（平均1.43 ms），单跑向量71.2%（平均0.35 ms），用标准SQL的**`UNION ALL`配合`GROUP BY doc_id`累加RRF得分**后，召回率升到**95.8%**，平均延迟**0.96 ms**；内置`DBMS_HYBRID_SEARCH`召回95.4%、平均1.53 ms，端到端差0.57 ms（约1.60倍）。JSON封装解析是可能的开销来源之一，但本实验测得的是两条完整路径的端到端耗时；原生SQL还避开了内置接口多路`knn`传权重报`1235`的限制，且跨MySQL生态通用。

![图7 自编译seekdb v1.4.1.0标量过滤选择率翻转与Plan Cache污染对照（a）、5,000文档混合检索Recall@10（b）与延迟对比（c）](images/fig_06_filter_and_hybrid.png)

---

### 2.5 主流向量检索引擎横向对比与流式基准思考

为了定位`seekdb`在当前向量库生态里的位置，我们翻阅了七款常见引擎的一手文档，按定位、索引、过滤融合和流式写入整理成表3。

**表3 七款主流向量检索引擎架构、索引与流式策略横向对照**

| 引擎（参考版本） | 定位与事务 | 核心索引支持 | 过滤与混合检索 | 流式写入策略与特点 |
| :--- | :--- | :--- | :--- | :--- |
| **`seekdb v1.4.1.0`** | 单机嵌入式/服务化关系+AI库，完整MVCC | `HNSW`/`SQ`/`BQ`、`IVF`族、`SINDI` | `ADAPTIVE SCAN`+B+树+原生BM25/RRF | 堆表异步双层HNSW+`REFRESH()`按需追平 |
| **`pgvector v0.8.7`[9]** | PostgreSQL扩展，完整ACID | `HNSW`、`IVFFlat`（`vector` 2k/`halfvec` 4k/`bit`） | `iterative_scan`+PG原生全文 | 前台事务同步维护索引页，高并发写易引发页锁争用 |
| **`Qdrant v1.18.2`[16][18]** | Rust分布式向量库，无多表事务 | 分段`HNSW`+补边Filterable HNSW+`ACORN` | Planner在直扫、补边图与ACORN间切换 | 分段写缓冲+后台段合并 |
| **`Milvus v2.5/2.6`[20]** | 云原生分布式存算分离向量库 | `HNSW`、`IVF`、`SCANN`、`DiskANN`、稀疏倒排 | 位图预过滤+多路`AnnSearchRequest` RRF | Growing Segment流式接收+后台封口建图 |
| **`Elasticsearch v9.x`[21]** | 分布式全文+向量搜索引擎 | Lucene分段`HNSW`+BBQ/Int8量化 | Lucene倒排预过滤+原生BM25/RRF | 近实时段刷新+后台段合并 |
| **`Chroma`[22]** | 轻量嵌入式向量库 | 本地内存/持久`HNSW` | 元数据过滤+基础全文 | 本地段追加写，高吞吐并发写下建图阻塞较明显 |
| **`Faiss`[13]** | 纯C++/Python算子库，无事务 | `Flat`/`IVF`/`PQ`/`SQ`/`HNSW`全谱系 | 位图/`IDSelector` | 面向静态批建，动态增删与崩溃恢复需上层自建 |

我们还查阅了OceanBase官方基于VectorDBBench发布的千万级流式检索对比文章[23]。阅读时我们注意到，各家引擎对同步落盘（如`wait=true`）和后台建图阈值的默认参数不同，只看单组配置跑出来的QPS高低，没法直接分出谁强谁弱。对我们更有参考价值的是文章里`seekdb`自己的对照组：同步建图和异步两级图的快照召回率只差约0.3个百分点，说明异步两级图用短暂的后台追平时间，换来了更平稳的前台流式写入表现。

---

## 第三章 多模态AI方向：库内检索与AI派生列并发维护恢复协议

### 3.1 跨模态表征特点与库内AI执行层次

前两章讨论的向量检索都默认向量由应用层算好再写入数据库；多模态AI数据库进一步把文本、图片和AI模型派生的向量、摘要放进数据库统一管理。

为了理解跨模态检索对存储层的要求，我们读了CLIP[24]和SigLIP[25]。CLIP用4亿图文对做对比学习，把文本编码器和图像编码器输出投射到同一隐空间，支持以文搜图零样本迁移（图8）。SigLIP去掉了大批量Softmax对比损失的全局归约瓶颈，改为两两成对的Sigmoid二元损失（在单位归一化特征$\|\mathbf{x}_i\|_2 = \|\mathbf{y}_j\|_2 = 1$下）：

$$\mathcal{L}_{\text{SigLIP}} = -\frac{1}{|\mathcal{B}|} \sum_{i=1}^{|\mathcal{B}|} \sum_{j=1}^{|\mathcal{B}|} \ln \left( \frac{1}{1 + \exp\big(-z_{ij}(t\,\mathbf{x}_i \cdot \mathbf{y}_j + b)\big)} \right), \quad t = \exp(t') > 0$$

一个批次里绝大部分图文配对是负样本，SigLIP把偏置初始化为$b=-10$贴合稀疏负样本先验，在更小批量下就超过了同预算的Softmax CLIP。

![图8 CLIP双塔对比预训练与零样本跨模态语义对齐框架（图源：Radford等，2021）](images/fig_07_clip_dual_encoder.png)

读完这两篇论文，我们重点整理了它们对数据库存储层提出的三条约束：
1. **只有表示空间兼容的向量才能共用同一张索引图**：两批向量能否放进同一列、同一张HNSW图直接算距离，取决于它们是否落在同一套对齐表示空间内、维度一致且距离度量相同，不能简单按模态是否相同一概而论。如果采用同一套CLIP或SigLIP配对双塔，文本编码器和图像编码器把图文映射到同一个对齐空间，检索时就可以直接用配对文本编码器生成的查询向量，去查配对图像编码器建好的图像HNSW索引；双塔普遍存在的Modality Gap（同语义图文余弦相似度常在`0.15–0.35`，同模态内可达`0.75–0.98`）影响的是跨路打分标定，并不妨碍共享空间内的以文搜图。即便两批向量维度碰巧相同（例如两套不同的512维模型），只要表示空间未对齐，同样不能混建或原地覆写。我们在3.2节本地原型里使用的编码器互不兼容：`text_vec`的`schema_ver=1`输出512维写入`__ai_aux_text_vec`（索引`idx_text_hnsw`），升级后的`schema_ver=2`输出768维写入影子表`__ai_aux_text_vec_v2`（索引`idx_text_hnsw_v2`），`img_vec`的`schema_ver=1`输出256维写入`__ai_aux_img_vec`（索引`idx_img_hnsw`），`img_cap`存文本摘要写入`__ai_aux_caption`，因此按表示空间与列类型拆分独立辅表和独立向量图。
2. **原始图片和媒体文件不能塞进数据库行**：大二进制对象存表里会撑爆WAL日志和LSM合并放大。数据库里只存外部对象路径`img_uri`和内容校验和`img_sha256`，换图就同步改摘要并递增源版本号。
3. **外部AI推理必须挪出前台数据库事务**：一次图文编码或摘要调用动辄几十毫秒到数秒，还可能超时限流，在数据库事务里锁行调模型会直接拖垮并发写入和连接池。

按这三条约束，我们对比了三种库内AI执行架构：Pixeltable[26]在表模式里用声明式计算列和依赖DAG追踪多模态派生更新；OceanBase团队的IMLane[27]把服务端Python AI执行器拆进独立进程，靠共享内存和Apache Arrow零拷贝绕开GIL锁争抢；`seekdb v1.4.1.0`源码（`ob_dbms_ai_service.cpp`、`ob_hybrid_vector_refresh_task.cpp`等）已支持注册AI Endpoint和调用`AI_EMBED`、`AI_COMPLETE`和`AI_RERANK`函数，但这些函数暂不能声明为表的异步生成列，现有混合向量后台刷新也会和前台写在同一行撞锁。客户端包`pylibseekdb`走的是本地Unix Socket连独立子进程，和服务端执行框架IMLane属于不同的架构层次。

---

### 3.2 多模态AI派生列的并发维护与恢复协议设计

把模型推理挪出事务改成异步执行后，并发增删改、超时重试、响应乱序、模型升级和进程崩溃这几个问题都需要自行处理。参考事务型出箱模式[28]，借助`seekdb`原生的`READ COMMITTED`事务、`FOR UPDATE SKIP LOCKED`和`ORGANIZATION HEAP`异步HNSW，我们设计了一套解耦维护与恢复协议（整体架构见图9，核心写回控制流与行生命周期状态机分别见图10和图11），并在本地编译的`seekdb`上用SQL协议原型配多线程Worker和故障注入模拟器逐项跑通验证。

![图9 多模态AI派生列解耦写入、目录指针切换与外部异步维护架构](images/fig_08a_ai_arch.png)

表结构按职责拆成四部分：主表`doc_main`存业务数据、全局唯一且永不复用的不可变`row_uid`以及源版本号；按派生列和表示空间各自建`ORGANIZATION HEAP`辅表（512维文本向量、256维图像向量、文本摘要分别落入独立辅表），把互不兼容的向量空间和维度隔离开；列目录表`__ai_col_meta`记录活跃辅表和升级影子表指针；事务型出箱队列`__ai_outbox`持久化异步推理任务。

围绕并发维护和故障恢复里最常见的六个场景，我们做了下面六项设计：

1. **派生更新与事务回滚**：前台插入新文档或改写依赖源列（正文、图片摘要）时，在同一笔短事务里做三件事（图9步骤①–③）：更新主表并递增源版本号`expected_ver`、把辅表置为`PENDING`（`is_fresh=0`）、往`__ai_outbox`写一条带当前版本输入快照的任务（载荷列用`MEDIUMTEXT`，防大文本截断回滚前台事务）。前台事务一旦`ROLLBACK`，出箱任务原子消失，后台Worker不会收到幽灵请求。改无关业务列时不改源版本号也不入队。出箱里自带输入快照后，Worker推理期间不需要加锁，也不用回查主表，避免并发改版后把新文本的结果写回旧版本号。
2. **版本校验与乱序任务防护**：慢请求后到达可能把新版本向量覆盖回旧版本。结合1.4节实测，全部Worker会话必须显式固定在**`READ COMMITTED`**隔离级别，避免在`REPEATABLE READ`下锁完出箱再改辅表撞出`code=6235`。写回走**围栏优先的两阶段原子短事务**（图10）：
   - 第一步先锁出箱表核对当前Worker是否仍持有租约，受影响行数不为1说明租约过期已被接管，立刻`ROLLBACK`，拦住僵尸Worker；
   - 第二步围栏通过后，用分层单调条件更新辅表，同时校验`expected_ver=:v`匹配最新版本，并依次按`schema_ver`、`ai_ver`和全局单调自增`task_id`递增推进（保留`:s=ai_schema_ver`守卫，防旧模型任务凭更大的`task_id`覆写新模型）；如果推理期间前台已经改了新版本，在RC隔离级别下这条条件更新会返回0行，随后跟着事务`COMMIT`把这条出箱记录关掉，不会撞出`code=6235`报错：

```sql
SET SESSION TRANSACTION ISOLATION LEVEL READ COMMITTED;
BEGIN;
-- Step 1(围栏优先): 校验租约归属并释放active_key，ROW_COUNT() !=1立即ROLLBACK
UPDATE __ai_outbox
SET state = 2, active_key = NULL
WHERE task_id = :tid AND state = 1 AND lease_owner = :owner;

-- Step 2(分层单调CAS): 校验最新期望版本，防乱序旧任务或旧模型覆写
UPDATE __ai_aux_text_vec
SET vec_val = :vec, ai_ver = :v, ai_schema_ver = :s, last_task_id = :tid,
    ai_status = 1, is_fresh = 1
WHERE row_uid = :u AND expected_ver = :v
  AND (
        :s > ai_schema_ver
     OR (:s = ai_schema_ver AND :v > ai_ver)
     OR (:s = ai_schema_ver AND :v = ai_ver AND :tid > last_task_id)
  );
COMMIT;
```

![图10 READ COMMITTED下围栏优先两阶段原子写回控制流](images/fig_08b_writeback_flow.png)

3. **删除重建与防旧任务复活**：如果辅表直接按业务主键`doc_id`关联，删掉`doc_id=2`再重插一条新`doc_id=2`时，在途旧推理回来就会把旧向量写到新行上（ABA问题）。引入不可变`row_uid`后，新旧两行彻底隔开，旧任务写回匹配不到行直接失效。删文档时，不管辅表行当时处在哪个状态，前台都在同一笔事务里**直接物理`DELETE`辅表行**，不靠软删墓碑留着旧向量；物理删行写进日志后，后台再由**Change Stream `DF_DELETE`异步把旧节点从内存HNSW图里清掉**（两阶段处理见图11右侧），避免向量图一直占着内存。
4. **模型版本升级（影子辅表在线切换）**：模型从512维升到768维或换隐空间时，不能在旧HNSW图里原地覆写。协议把控制面切换和数据回填分开（图9中上部）：先建好新维度的影子辅表和独立HNSW图，再以$O(1)$代价改一下列目录`__ai_col_meta`进入双写回填期。新写入同时进新旧两张表，历史行由后台扫描器在独立只读事务下用**非阻塞快照读**主表并异步回填影子表（$O(N)$后台开销，不锁前台写）。影子表全部就绪且调`REFRESH`追平内存图后，再通过`__ai_col_meta`以$O(1)$原子切走活跃表指针。同维度局部重算时，扫描器推进派发水位也要带`expected_ver` CAS并补全漏扫条件，防止扫描间隙遇到前台改版导致行永远停在旧版本。
5. **故障恢复与死信重放**：Worker靠`FOR UPDATE SKIP LOCKED`并发抢单并写毫秒级租约截止时间，遇到429限流按指数退避推后`next_retry_ms`。Worker中途崩溃或数据库`kill -9`重启后，未完成任务仍在持久化出箱表里，租约到期即由存活Worker接管重做。碰到损坏图片等毒丸输入，超重试上限后在单事务内原子标记辅表`FAILED`（带`expected_ver`校验，不覆盖更新的`READY`版本）并把出箱唯一去重键`active_key`置`NULL`，不阻塞其他行，源数据修复后可直接重新入队恢复。辅表行在三种状态间的流转和删除回收路径见图11，各状态对应的字段约束是：`PENDING`时`ai_status=0`、`is_fresh=0`（保留旧向量，出箱里的`active_key`不为空）；`READY`时`ai_status=1`、`is_fresh=1`且`ai_ver=expected_ver`；`FAILED`时`ai_status=2`、`is_fresh=0`，同时把`active_key`置成`NULL`。

![图11 辅表行生命周期状态机与Change Stream异步HNSW节点回收](images/fig_08c_row_lifecycle_fsm.png)
6. **非多版本HNSW下的三档读语义**：`seekdb`的异步HNSW内存图不是MVCC多版本结构。新向量覆盖旧向量并把旧ID记入删除位图后，早先开启的`REPEATABLE READ`快照无法从图里查回旧向量；辅表写回`ai_status=1`也只说明堆表落盘，不代表内存HNSW图已刷新。检索层按业务需求显式分成三档：
   - **`STALE_OK`（低延迟最佳努力档）**：允许待刷新行暂用旧向量参与检索，批量改正文时搜索不断流；
   - **`FRESH_FILTER`（索引过滤新鲜档）**：靠持久化布尔列`is_fresh`走复合索引`idx_fresh_schema`（索引列为`ai_schema_ver`、`is_fresh`和`row_uid`），只返回已追平目标模型的行；
   - **`STRICT`（强一致审计档）**：先用`SELECT 1 ... WHERE ai_status<>1 LIMIT 1`走纯索引扫描（$O(\log N)$）确认无待处理或失败行，再调用`DBMS_INDEX_MANAGER.REFRESH()`追平内存HNSW图。但需要收窄并发写入期间的保证：状态检查通过后，如果前台并发提交新正文使某行回到`PENDING`，随后执行`REFRESH()`只能把已写入堆表的向量刷进内存图，无法让尚在推理中的新向量就绪，回主表读正文就会出现“新正文配旧向量”的跨版本错位。因此我们将强一致审计按场景明确为两档承诺：在线异步HNSW路径承诺对本次返回的正文与向量做同版本核对（主表`text_ver`与辅表`ai_ver`、`expected_ver`三者相等且`ai_status=1`），在`REFRESH()`与检索回表后补做版本核对和二次`ai_status<>1`探针，检测到并发改版即拒绝返回并重试，直到写入追平；历史时点审计路径则承诺对指定审计时点$T$可见且满足过滤条件的全部记录，按$T$时刻的数据版本和目标模型版本计算精确Top-$K$。由于`text_ver`只是行内版本号，同一时点不同行可处在各自版本，仅按`row_uid`和`ver`建历史向量表还无法界定跨行候选集合；因此系统在$T$的`REPEATABLE READ`一致性快照上生成持久化审计清单`__ai_audit_manifest`，固定当时满足过滤条件的全部`row_uid`、源版本`src_ver`、目标模型版本`schema_ver`、过滤属性及正文快照，再配合不可变向量快照表`__ai_aux_text_vec_hist`（主键为`row_uid`、`ver`和`schema_ver`），按清单等待所有对应历史向量齐备后仅对清单内固定版本的向量做精确检索。$T$之后新插入的行不在清单内，不参与历史审计；$T$之后更新的行仍按清单固定的旧版本检索；$T$之后从主表删除的行因清单与不可变快照表仍保留其正文快照和历史向量，依然参与本次审计Top-$K$计算。

把2.4节的过滤融合、3.1节的共享空间编码与本节的派生列维护串到一次完整业务查询里，以电商场景检索“雨天可穿的红色外套”且限定类目`category='服装'`为例：查询文本先送入配对CLIP文本编码器，得到位于图像对齐空间的查询向量，指向由配对图像编码器维护的辅表索引`__ai_aux_img_vec`；同时保留原始查询文本，指向主表商品描述的BM25全文索引。两路检索在各自取候选前先叠加相同的业务条件`category='服装'`（若按新鲜档读取，图像路同时叠加`is_fresh=1`过滤待刷新行）：图像路按2.4节自适应过滤规则（选择率宽松走迭代过滤，严格走B+树预过滤重排）取Top-50候选，BM25全文路按同一类目条件筛选后取Top-50候选。随后两路候选按`row_uid`（对应商品`doc_id`）用2.4节的`UNION ALL`配合`GROUP BY`计算RRF得分（$k=60$），取最终Top-10回主表返回商品标题、正文和`img_uri`。在这条链路中，自适应标量过滤切换（2.4节5万行表）、两路各取Top-50的SQL RRF融合（2.4节5,000文档表）以及辅表异步维护与三档读（本节表4）已在本地`seekdb`实机验证；真实GPU上的CLIP跨模态推理和跨表标量条件下推属于结合论文的完整系统设计（本地原型以确定性HTTP模拟推理替代GPU模型，且外部拆表原型需冗余类目列或内核辅助表化后才能直接下推主表过滤条件）。

我们在本地编译的`seekdb v1.4.1.0`上写了一套覆盖全部并发、读一致性和10线程故障注入场景的验证测试，结果见表4。

**表4 多模态AI派生列协议并发与恢复场景实机验证汇总**

| 验证场景 | 注入的并发交错或故障 | `seekdb v1.4.1.0`实机观测结果 |
| :--- | :--- | :--- |
| **（1）乱序写回与大载荷** | 插入超1.5 KB文本；Worker持`v=1`期间前台改`v=2`提交 | 大载荷无截断；`v=1`写回零`6235`且被分层CAS拒写，`v=2`成功落盘 |
| **（2）删除重建防ABA与图回收** | 删除`doc_id=2`物理删辅表行并重插同`doc_id`新`row_uid` | 僵尸旧任务拒写；`REFRESH`后HNSW仅检索到新行，旧节点彻底移出图 |
| **（3）512d→768d影子升级与竞态** | 构造同维扫描间隙竞态；另测512d→768d影子表双写回填与切换 | 竞态下不误推水位且无漏扫；768d影子表追平后毫秒级原子切指针命中Top-1 |
| **（4）租约接管与死信重放** | Worker A持租约挂起超时由B接管；注入400毒丸后修复重放 | A晚提交在Step 1围栏被拦；毒丸转`FAILED`释放去重键，修复后正常恢复`READY` |
| **（5）三档读、`STRICT`双会话与历史审计清单** | 验证三档读计划；双会话交错：A过探针后B改`doc_id=1`为`v=2`并暂停Worker，A执行`REFRESH`与检索；另测时点$T$审计清单：$T$时甲（`doc_id=101`，`v=5`，向量待写）与乙（`doc_id=102`，`v=2`）符合`category='服装'`（丁非该类目），$T$后删甲、改乙为`v=3`并插最近邻丙（`doc_id=103`，`v=1`），对比$K=2$历史审计与当前态查询 | 探针走`idx_status`纯索引扫描，`FRESH_FILTER`命中复合索引；无后置核对复现跨版本错位（`v=2`正文配`v=1`旧向量），加核对后拦截重试并在`v=2`写回后对齐返回；审计清单补齐甲`v=5`后（缺失数1→0），历史审计@$T$返回甲（101，源v5/向量v5，$L_2$=0.4000）与乙（102，源v2/向量v2，$L_2$=0.7000）；当前态查询返回丙（103，源v1/向量v1，$L_2$=0.2000）与乙（102，源v3/向量v3，$L_2$=0.6000） |
| **（6）数据库`kill -9`与10线程压测** | 领单后强杀数据库；3轮×15 s注入429限流、Worker崩溃与毒丸 | 约1.5 s重启并自动消化在途任务；累计近4,000次读写、450次429重试与51次崩溃接管，**0次`code=6235`**、3/3轮100%收敛 |

在外部用SQL拆表做原型有两处明显局限：3个派生列全开时，前台单行插入要同时维护主表、多张辅表和出箱表（稳态耗时约7 ms）；跨独立表的业务标量条件也没法直接下推给辅表的`ADAPTIVE SCAN`，无法随主表`FORK TABLE`一体化克隆。如果以后要把多模态AI列真正做到`seekdb`内核里，更合适的做法是做成共享隐藏主键的内部辅助表，把跨表谓词下推和主表生命周期管理直接接起来。

---

## 第四章 总结与学习体会

在这一阶段的学习中，我们从《数据库原理及应用》课本里的单机关系数据库知识出发，按比赛要求的三个方向阅读了28篇论文与官方文档，并在本地WSL2环境下用Bazel编译了`seekdb v1.4.1.0`，跑通了Rust单元测试、`mysqltest`回归和各章涉及的实机实验。过程中我们也排查出了本地部分C++单测链接`liboceanbase.so`时`libcurl.a`与Rust `curl-sys`符号冲突的原因，熟悉了MVCC、检查点、向量过滤和AI服务等模块的源码位置。

以前在课上学数据库时，存储、索引、事务和日志是分开学的。读完这些论文和`seekdb`源码后，我们发现这些模块在引擎里相互制约：异步向量索引依赖的Change Stream一旦消费阻塞，会沿着`cs_min_dep_lsn`阻碍底层PALF日志回收；范围过滤查询会同时受到优化器直方图、Plan Cache模板参数化和执行器运行时翻转的影响；异步内存HNSW的非多版本特性、存储层的行锁实现以及`READ COMMITTED`与`REPEATABLE READ`在写冲突上的差异，直接决定了第三章多模态AI派生列并发协议怎么设计。

把论文、源码和实机测试对照着过完一遍后，我们对单机内核、向量混合检索和多模态AI派生列的实现细节有了更具体的认识，为接下来决赛阶段的黑客松编码开发做好了准备。

---

## 参考文献

- **[1]** Patrick O'Neil, Edward Cheng, Dieter Gawlick, Elizabeth O'Neil. *The Log-Structured Merge-Tree (LSM-Tree)*. Acta Informatica, Vol. 33, No. 4, pp. 351–385, 1996. `https://doi.org/10.1007/s002360050048`
- **[2]** Zhenkun Yang, Chuanhui Yang, Fusheng Han, Mingqiang Zhuang, Bing Yang, Zhifeng Yang, Xiaojun Cheng, Yuzhong Zhao, Wenhui Shi, Huafeng Xi, Huang Yu, Bin Liu, Yi Pan, Boxue Yin, Junquan Chen, Quanqing Xu. *OceanBase: A 707 Million tpmC Distributed Relational Database System*. Proceedings of the VLDB Endowment, Vol. 15, No. 12, pp. 3385–3397, 2022. `https://doi.org/10.14778/3554821.3554830`
- **[3]** Hal Berenson, Phil Bernstein, Jim Gray, Jim Melton, Elizabeth O'Neil, Patrick O'Neil. *A Critique of ANSI SQL Isolation Levels*. Proceedings of the ACM SIGMOD International Conference on Management of Data, pp. 1–10, 1995. `https://doi.org/10.1145/223784.223785`
- **[4]** Atul Adya. *Weak Consistency: A Generalized Theory and Optimistic Implementations for Distributed Transactions*. PhD Thesis, Massachusetts Institute of Technology (MIT/LCS/TR-786), 1999. `https://pmg.csail.mit.edu/papers/adya-phd.pdf`
- **[5]** Michael J. Cahill, Uwe Röhm, Alan D. Fekete. *Serializable Isolation for Snapshot Databases*. Proceedings of the ACM SIGMOD International Conference on Management of Data, pp. 729–738, 2008. `https://doi.org/10.1145/1376616.1376690`
- **[6]** C. Mohan, Don Haderle, Bruce Lindsay, Hamid Pirahesh, Peter Schwarz. *ARIES: A Transaction Recovery Method Supporting Fine-Granularity Locking and Partial Rollbacks Using Write-Ahead Logging*. ACM Transactions on Database Systems, Vol. 17, No. 1, pp. 94–162, 1992. `https://doi.org/10.1145/128765.128770`
- **[7]** Jianyang Gao, Cheng Long. *RaBitQ: Quantizing High-Dimensional Vectors with a Theoretical Error Bound for Approximate Nearest Neighbor Search*. Proceedings of the ACM on Management of Data (SIGMOD 2024), Vol. 2, No. 3, Article 167, pp. 1–27, 2024. `https://doi.org/10.1145/3654970`
- **[8]** Jianyang Gao, Yutong Gou, Yuexuan Xu, Yongyi Yang, Cheng Long, Raymond Chi-Wing Wong. *Practical and Asymptotically Optimal Quantization of High-Dimensional Vectors in Euclidean Space for Approximate Nearest Neighbor Search*. Proceedings of the ACM on Management of Data (SIGMOD 2025), Vol. 3, No. 1, Article 34, 2025. `https://doi.org/10.1145/3709684`
- **[9]** pgvector Contributors. *pgvector: Open-Source Vector Similarity Search for Postgres (v0.8.7)*. Official Documentation, 2026. `https://github.com/pgvector/pgvector`
- **[10]** Chunming Ma, Xujia Li, Quanqing Xu, Chuanhui Yang, Lei Chen. *StreamPLAID: Efficient Incremental Indexing via Monotonic Radius Hierarchical Partitioning for Multi-Vector Retrieval*. Proceedings of the VLDB Endowment, Vol. 20, No. 3, pp. 899–911, 2026. `https://doi.org/10.14778/3860016.3860049`
- **[11]** Yu. A. Malkov, D. A. Yashunin. *Efficient and Robust Approximate Nearest Neighbor Search Using Hierarchical Navigable Small World Graphs*. IEEE Transactions on Pattern Analysis and Machine Intelligence, Vol. 42, No. 4, pp. 824–836, 2020. `https://doi.org/10.1109/TPAMI.2018.2889473`
- **[12]** Suhas Jayaram Subramanya, Devvrit, Rohan Kadekodi, Ravishankar Krishnaswamy, Harsha Vardhan Simhadri. *DiskANN: Fast Accurate Billion-Point Nearest Neighbor Search on a Single Node*. Advances in Neural Information Processing Systems 32 (NeurIPS 2019), pp. 13748–13758, 2019. `https://papers.nips.cc/paper/2019/hash/09853c7fb1d3f8ee67a61b6bf4a7f8e6-Abstract.html`
- **[13]** Meta Research / Faiss Contributors. *Faiss Indexes and Index Selection Guidelines*. Official Faiss Wiki, 2025. `https://github.com/facebookresearch/faiss/wiki/Faiss-indexes`
- **[14]** Ant Group Vector Database Team. *VSAG: Vector Indexing Library*. Official Project Repository, 2026. `https://github.com/antgroup/vsag`
- **[15]** Siddharth Gollapudi, Neel Karia, Varun Sivashankar, Ravishankar Krishnaswamy, Nikit Begwani, Swapnil Raz, Yiyong Lin, Yin Zhang, Neelam Mahapatro, Premukumar Srinivasan, Amit Singh, Harsha Vardhan Simhadri. *Filtered-DiskANN: Graph Algorithms for Approximate Nearest Neighbor Search with Filters*. Proceedings of the ACM Web Conference 2023 (WWW '23), pp. 3406–3416, 2023. `https://doi.org/10.1145/3543507.3583552`
- **[16]** Andrei Vasnetsov. *Filterable HNSW Without Recall Loss*. Qdrant Technical Articles, 2019. `https://qdrant.tech/articles/filterable-hnsw/`
- **[17]** Liana Patel, Peter Kraft, Carlos Guestrin, Matei Zaharia. *ACORN: Performant and Predicate-Agnostic Search Over Vector Embeddings and Structured Data*. Proceedings of the ACM on Management of Data (SIGMOD 2024), Vol. 2, No. 3, Article 120, pp. 1–27, 2024. `https://doi.org/10.1145/3654923`
- **[18]** Dylan Couzon, Meina Ghafouri. *Filtered Vector Search: What ACORN Fixes, and What Fixes ACORN*. Qdrant Engineering Blog (v1.18.2), 2026. `https://qdrant.tech/articles/filtered-vector-search-acorn/`
- **[19]** Gordon V. Cormack, Charles L. A. Clarke, Stefan Büttcher. *Reciprocal Rank Fusion Outperforms Condorcet and Individual Rank Learning Methods*. Proceedings of the 32nd International ACM SIGIR Conference, pp. 758–759, 2009. `https://doi.org/10.1145/1571941.1572114`
- **[20]** Zilliz / Milvus Contributors. *Multi-Vector Hybrid Search*. Milvus v2.5.x Official User Guide, 2025. `https://milvus.io/docs/v2.5.x/multi-vector-search.md`
- **[21]** Elastic NV. *Elasticsearch kNN Search and Dense Vector Field Documentation*. Official Documentation, 2026. `https://www.elastic.co/guide/en/elasticsearch/reference/current/knn-search.html`
- **[22]** Chroma Team. *Chroma Architecture and Collection Documentation*. Official Documentation, 2026. `https://docs.trychroma.com/`
- **[23]** OceanBase 团队. *VectorDBBench StreamingPerformanceCase 技术博客与流式基准仓库*. 2026. `https://github.com/oceanbase/vdb-streambench`
- **[24]** Alec Radford, Jong Wook Kim, Chris Hallacy, Aditya Ramesh, Gabriel Goh, Sandhini Agarwal, Girish Sastry, Amanda Askell, Pamela Mishkin, Jack Clark, Gretchen Krueger, Ilya Sutskever. *Learning Transferable Visual Models From Natural Language Supervision*. Proceedings of ICML 2021, PMLR Vol. 139, pp. 8748–8763, 2021. `https://proceedings.mlr.press/v139/radford21a.html`
- **[25]** Xiaohua Zhai, Basil Mustafa, Alexander Kolesnikov, Lucas Beyer. *Sigmoid Loss for Language Image Pre-Training*. Proceedings of IEEE/CVF ICCV 2023, pp. 11975–11986, 2023. `https://doi.org/10.1109/ICCV51070.2023.01100`
- **[26]** Pixeltable Team. *Computed Columns and Multimodal Table Architecture*. Official Documentation, 2026. `https://docs.pixeltable.com/platform/computed-columns`
- **[27]** Chenyang Zhang, Linjun Lu, Qingfeng Pan, Chen Xu, Xianzhong Cao, Quanqing Xu, Chuanhui Yang. *IMLane: Composable Framework for Efficient AI Function Execution in Database Engine*. Proceedings of the VLDB Endowment, Vol. 19, No. 12, pp. 4223–4236, 2026. `https://doi.org/10.14778/3827998.3828028`
- **[28]** Chris Richardson. *Pattern: Transactional Outbox*. Microservices.io Architecture Patterns, 2025. `https://microservices.io/patterns/data/transactional-outbox.html`
