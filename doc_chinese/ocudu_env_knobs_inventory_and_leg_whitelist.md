# OCUDU_* 环境旋钮清单 + 验收腿白名单（**生成物** + 人工判读）

> 范围是**整棵树**（`lib/`、`apps/`、`include/`、`tests/`、`utils/`）：直接 `getenv("OCUDU_*")`，以及通过 `env_us`、`env_unsigned`、`stage_repeat`、`compute_units_from_env` 等 helper 传入变量名的读取。
> 2026-10-01 从 `phy_latency/knob_inventory.md` 上移到本目录并改名（旧路径只作历史）。

> 生成方式：`python3 doc_chinese/phy_latency/wip/gen_knob_inventory.py > doc_chinese/ocudu_env_knobs_inventory_and_leg_whitelist.md`
> 本次生成：commit `846eb873d9`。**不要手改正文**——改生成器或改人工判读小节。
> ⚠ 这条重定向命令只输出 §1–§3；§4–§8 是人工判读节，重新生成后必须从旧文件接回，切勿让重定向直接覆盖。
> （生成器把**生成那一刻的 HEAD**写进这一行；要把这一行也追平 HEAD，就重跑生成器再提交一次——那一次是纯文档差异。）
>
> **读取点**默认取交付代码中的首个读取点；若同一旋钮同时被 test 与交付代码读取，显示交付代码的那一处。
> **默认值**是**从守卫表达式读出来的**（`ON` = 不设或非 0 都开；`OFF` = 必须显式置 1；`AUTO` = 由别处推导；`= 14` / `= "vdsp"` = 默认是一个**值**而不是开关，腿不设它时用的就是这个值；`?` = 需要读注释）。
> 生成器只认**本旋钮自己那次读取**的守卫（窗口在下一个旋钮的读取处截断），并且只认几种写法：`?` 里绝大多数是「置位即开」的探针/实验选择器（`static const bool x = (std::getenv("X") != nullptr);`），生成器**故意不把它们判成 `ON`** —— §1 是验收腿白名单，**宁可漏，不可错**。
> 少数默认值是值/模式或消费方决定的（如 `OCUDU_CE_HOST_SCALARS`、depth-3 的 gate/compute-units/fallback、depth-4 的 model/sample），生成器用 `AUTO`/具体值覆盖；覆盖清单是 `gen_knob_inventory.py` 的 `DEFAULT_OVERRIDES`，每项都按当前代码核对。
> 「记录提及」统计的是**其它文档**的引用，**不含本文件自身**（避免清单列出后自我证明）；因此人工判读节中的补充说明不会改变该列。
> **飞过的腿数**来自所有工作流日志根（`doc_chinese/*/wip/logs`，含最初的 `phy_pipeline_gpu/wip/logs` 与 `macos_thread_priority/wip/logs`）里 `*.log.stderr` 顶部的 `knob : NAME=VALUE` 登记行 —— 这是**唯一能区分「新仪器」与「已退役」的一列**，源码里两者长得一样；只扫一个根会把另一条工作线飞过的旋钮报成「从没飞过」✗。**什么叫一条 leg**（本表这一列的计量单位）：**一次空口运行 + 一份配置** = 一个 arm、一对日志、一份 `.protocol.txt`，是本工作流的**证据原子**（要么可引用、要么作废重飞）；词源是飞行试验里的一个航段 —— 定义见 `run_leg.sh` 头部与计划文档 11.102 ✓。
> ⚠ **本次生成时所有 leg 日志根里都没有 `*.log.stderr`**（扫描 `doc_chinese/*/wip/logs`）：下面「飞过的腿」全为 0，§3.1 的「没有腿登记行」只说明没有可核对的日志，**不能据此判定退役**；历史腿计数见早先提交，恢复日志后重跑生成器即可恢复该列。

合计 **215** 个旋钮：**26** 个默认 `ON`（`OCUDU_DFT_RELEASE_TOKENS_EARLY` 于 2026-09-28 由 OFF 改为 ON：**理由 = 输入保持**，见开发文档 6.157；6.156 当初写的"吃掉接收尾巴 60-70×"**已被 6.157 撤回**）（= 交付形态的一部分）；**0** 个有腿登记行、**191** 个只在记录里出现过、**24** 个两处都没有；其中 **34** 个的首个读取点在 `test/`（离线臂）。（本次可扫描 leg 日志 0 个。）

## 1. 交付形态的一部分（默认 `ON`）——**验收腿上不许出现「改成 OFF」的值**

| 旋钮 | 默认 | 读取点 | 飞过的腿 | 说明 |
|---|---|---|---|---|
| `OCUDU_CE_CFO_FUSED` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:730` | 0 | CE：CFO 估计与应用合并为一条派发（`=0` 回退拆分路径） |
| `OCUDU_CE_CORR_DEV` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:468` | 0 | CE：相关矩阵在设备端构造（`=0` 回退主机构造） |
| `OCUDU_CE_CORR_FENCED` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:459` | 0 | CE：相关前缀走带 fence 的路径，避免 K1 读到半写矩阵 |
| `OCUDU_CE_CORR_MERGED` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:775` | 0 | CE：A 与 R_hp 合并到一次派发 |
| `OCUDU_CE_CORR_PAIR` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:820` | 0 | CE：fenced 路径上两组相关矩阵合并构造 |
| `OCUDU_CE_DEV_SIGMA2` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:1008` | 0 | CE：噪声方差在设备端计算 |
| `OCUDU_CE_DEV_STATS` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:790` | 0 | CE：设备端计算统计量（RSRP/EPRE 等） |
| `OCUDU_CE_DEV_TA` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:841` | 0 | CE：定时提前量在设备端计算 |
| `OCUDU_CE_DEV_Y` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:997` | 0 | CE：设备端写出 pilot y 向量，省主机拷贝 |
| `OCUDU_CE_EDGE_FUSE` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:615` | 0 | CE：edge 相关组并入融合 command buffer |
| `OCUDU_CE_GPU_INVERT` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.h:540` | 0 | CE：相关矩阵求逆在 GPU/Metal 上执行 |
| `OCUDU_CE_HOLD_EXTRACTION` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:668` | 0 | CE：提取阶段 command buffer 为 weights 阶段保持打开，合并提交 |
| `OCUDU_CE_K0A_RATIO_DEV` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:520` | 0 | CE：K0/A 比值在设备端计算 |
| `OCUDU_CE_SIGMA2_EPRE` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:885` | 0 | CE：噪声方差与 EPRE 求和合并为一条派发 |
| `OCUDU_CE_TAIL_DEV` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:624` | 0 | CE：edge/tail 相关矩阵在设备端构造 |
| `OCUDU_CE_Y_DIRECT` | ON | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:4233` | 0 | 信道估计直接读 y（省一次 gather） |
| `OCUDU_DEMOD_DEFER_ENCODE` | ON | `lib/phy/upper/channel_modulation/metal/demodulation_mapper_metal.cpp:200` | 0 | 解映射延迟编码（融合车道的分组形状） |
| `OCUDU_DEPTH3_SHARED_ENGINE` | ON | `lib/phy/upper/channel_processors/pusch/pusch_depth3_engine_cache.cpp:20` | 0 | WP1：默认共享 regular/UCI 的 depth-3 engine stock（8 个 model engine）；`=0`/false/off/no 回退 per-arm（16 个）。以结构收益和无负收益证据设为默认 ON。 |
| `OCUDU_DFT_OPEN_BLOCK` | ON | `lib/phy/generic_functions/metal/ocudu_dft_metal_engine.mm:1201` | 0 | 前端一个时隙的变换合成一条派发（P2-B′，V1 −38.7% 的那一刀） |
| `OCUDU_DFT_RELEASE_BLOCK` | ON | `include/ocudu/phy/phy_pipeline_grid_ready.h:295` | 0 | D1 交棒：前端块**不提交**就交给车道（融合车道的定义之一，5.9.49 起默认开） |
| `OCUDU_DFT_RELEASE_TOKENS_EARLY` | ON | `lib/phy/generic_functions/metal/ocudu_dft_metal_engine.mm:1278` | 0 | P2-E：输入令牌在"最后一个读输入的派发"之后释放（默认开的理由 = 去掉输入保持；**不是接收尾巴的修复** —— 见开发文档 6.157） |
| `OCUDU_EQ_DEFER_ENCODE` | ON | `lib/phy/upper/channel_processors/metal/ocudu_equalizer_metal_engine.mm:2134` | 0 | 均衡：批量延迟编码（`=0` 回退逐符号） |
| `OCUDU_EQ_DEV_TABLES` | ON | `lib/phy/upper/channel_processors/metal/ocudu_equalizer_metal_engine.mm:463` | 0 | 均衡：gather 表在设备端构造 |
| `OCUDU_EQ_DIRECT_GRID` | ON | `lib/phy/upper/channel_processors/metal/ocudu_equalizer_metal_engine.mm:1466` | 0 | 均衡直接读网格（`y_gather` 消失，派发 10→6/跳） |
| `OCUDU_EQ_GATHER` | ON | `lib/phy/upper/channel_processors/metal/channel_equalizer_metal_factory.cpp:124` | 0 | 均衡：符号数据在设备端 gather（`=0` 回退主机 gather） |
| `OCUDU_LANE_FUSE_EQDEMOD` | ON | `lib/phy/upper/channel_processors/pusch/pusch_demodulator_impl.cpp:341` | 0 | PUSCH lane：均衡与解映射合并到同一 route/提交（`=0` 回退） |

## 2. 探针、实验臂与消去法（**不是**交付形态；默认 `OFF` 或需要显式给值）

| 旋钮 | 默认 | 读取点 | 飞过的腿 | 说明 |
|---|---|---|---|---|
| `OCUDU_CE_HOST_SCALARS` | AUTO | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:646` | 0 | **CE host-scalar 显式 A/B/回退（非交付默认）**：不设时跟随工厂的消费方要求——融合 gpu lane 不读 host 副本（交付读取 0/hop），AI arm 与 CPU-equalizer 混合路径需要副本；`=0` 关闭，任何非 0 强制打开。2026-12-30 第 15 轮真实 UE 的 gpu 腿在这个默认下 contract MET；`=1` 是 A/B 而不是交付形状，**不在白名单**。 |
| `OCUDU_LANE_ABLATE` | OFF | `lib/phy/metal/ocudu_metal_burst.mm:544` | 0 | 消去法总开关：各阶段的绑定换成 `lane_ablate_noop`（只换 kernel，网格/屏障/提交结构不变） |
| `OCUDU_LANE_ABLATE_EVERY` | ? | `lib/phy/metal/ocudu_metal_burst.mm:549` | 0 | **修饰符**（默认 1 = 每跳都消去；只在 `OCUDU_LANE_ABLATE=1` 时有意义）：`=8` = 每 8 跳消去 1 跳，全消去手机接不进来（p79） |
| `OCUDU_LANE_ABLATE_STAGE` | OFF | `lib/phy/metal/ocudu_metal_burst.mm:378` | 0 | **修饰符**（只在 `OCUDU_LANE_ABLATE=1` 时有意义）：只消去哪一**阶段族**——`front_end`/`ce`/`eq`/`demap`（`|` 或 `,` 组合），不设 = `all` = 历史行为；拼错的名字按 `all` 处理并打 WARNING。族级账单靠它，覆盖度看报告里的 `Q9-F5 ablation coverage`（开发文档 6.162） |
| `OCUDU_METAL_GPU_TIME` | OFF | `lib/phy/metal/ocudu_metal_queue.mm:327` | 0 | **探针**：给每条 cb 装 GPU 时间戳（per-label 表的来源；验收腿一直带着它） |
| `OCUDU_UL_PHASE_SEGMENTS` | OFF | `include/ocudu/support/executors/ul_pipeline_probe.h:3076` | 0 | **探针**：上行相位分段读数（验收腿一直带着它） |
| `OCUDU_UL_TIMING_EVENTS` | OFF | `include/ocudu/support/executors/ul_pipeline_probe.h:1678` | 0 | **探针（新，开发文档 6.240–6.243）**：打印**最慢的 K 次接收等待**与**最迟的 K 次 DL 交接**，各带**宿主墙钟**（`wall=` UTC + `epoch_ms=` + 窗口两端 `began_ms=`/`due_ms=`）、当时的 `load1`，以及**本进程在那个窗口里的 CPU 时间与自愿/非自愿切换增量**（`cpu=`/`ivcsw=`/`nvcsw=`/`base_age=`）—— 用来把 `[ul_rx_wait]` 的尖峰、DL 的迟到和 `.log` 里 `[RF] Real-time failure in RF` 的行对到**同一条时间轴**上。★ 判读只看 **`cpu=` 对窗口**：`cpu ≈ wait` ⇒ 进程一直有 CPU ⇒ 是**电台/USB 侧**晚；`cpu ≈ 0` 或 `ivcsw>0` ⇒ 进程没被调度 ⇒ **宿主调度**。（`load1` 是 60 s 平均，**看不见 10 ms 级事件**，别用它判 —— 纪律 78） |
| `OCUDU_UL_SLOT_TRACE` | OFF | `include/ocudu/support/executors/ul_pipeline_probe.h:1644` | 0 | **探针**：每**时隙**时间线（`=N` = 最多记 N 个时隙，非数字 = 开且用默认上限）。和上面两个一样被两条闸门当「任意值」接受，但它比相位分段宽得多，**验收腿不需要它**——只在追「某个时隙为什么晚」时开（开发文档 6.145⑹⑴；`=64` 曾打出 512 行，见 `ul_pipeline_probe.h` 的注） |
| `OCUDU_DFT_BACKEND` | = "vdsp" | `lib/phy/generic_functions/generic_functions_factories.cpp:201` | 0 | 前端变换的**后端选择**：`=vdsp`（Apple 上**不设就是它**，所以白名单接受）｜`=generic`（**A/B 对照臂**，n78 p170/p171、n1 p172/p173 用它跑 generic 那一侧）。非 Apple 平台根本不编进这条分支，所以这一行的「默认」只在 Apple 上有意义 |
| `OCUDU_DFT_BATCH_SYMBOLS` | AUTO | `lib/phy/generic_functions/metal/ocudu_dft_metal_engine.mm:108` | 0 | 前端批量：不设 = `AUTO`（= 一个时隙自己的符号数，n78 上是 **14**）｜`=1` = 每符号对照臂｜`=7`/`=2` 是中间臂。白名单只接受与 AUTO 等价的 `=14` |
| `OCUDU_CE_LANE_ORDER` | = "merged" | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:1614` | 0 | 信道估计的四种车道顺序：`merged`（**默认**，估计器的派发搭车道共享 cb）｜`event`｜`wait`/`host_wait`｜`burst`（旧名 `OCUDU_CE_FUSED_BURST`）。拼错的值打 error 并按 `merged` 跑（代码里那条 warning 的原文就写着 "using merged"）。白名单只接受 `=merged` |
| `OCUDU_UL_RX_HALF_SLOT` | OFF | `apps/units/flexible_o_du/split_8/helpers/ru_sdr_config_translator.cpp:107` | 0 | **P3-A 诊断（2027-01-02，默认 OFF；已判无效交付臂）**：非空/非 0 把 UHD 接收块从整槽改为半槽；lower PHY 建立半槽相位。实测固定半槽会切开一个符号，`host sample assembly` FAILED、contract NOT MET，且端到端仅约 7µs 收益；整槽默认不变，不能作为交付。 |
| `OCUDU_UL_STABILITY_WINDOWS` | OFF | `include/ocudu/support/executors/ul_pipeline_probe.h:2194` | 0 | **探针（只打印，白名单可带）**：`=K` 把**本次运行**按时间顺序切成 K 个等样本窗口，逐序列打印每个窗口的 median/p95 与**相对整腿值的最大偏离** —— 这就是本线定义的**运行稳定性**（用户 2026-10-01：稳定性 = *同一次运行内*统计量变化不大；**跨腿**差异是环境造成的，本来就会变）。★ 它**不采新数据**：直接重切探针已经保存的样本向量（本就按时间顺序追加），**报告期零热路径成本**；关着（不设或 `=1`）一个字都不打印。反向臂已实测：把实现改成「先排序再切片」，单测的**交替**输入立刻变红（开发文档 10.20） |
| `OCUDU_SCHED_VERBOSE` | OFF | `lib/support/scheduling/thread_sched_snapshot.cpp:227` | 0 | **探针（只打印，白名单可带）**：每个 worker 线程创建后**回读**它真正拿到的调度状态，一行 `[sched] thread=… id=… rt_intent=… req=… eff=… run=… posix=…/…`。★ 它回答的是本线开线时的悬案「我们请求的 QoS 到底生效没有」——**第一次跑就给了答案**：请求 `USER_INTERACTIVE` 的线程回读 `eff=UNSPECIFIED`，而**不调用** `pthread_setschedparam` 的非实时线程回读 `eff=USER_INITIATED`（开发文档 10.5）。两把钥匙：`ENABLE_FLOW_PROBES` 编译 + 本变量非 `0`；两者缺一即**一个字都不打印**（默认关） |
| `OCUDU_UL_WATCHDOG` | ? | `lib/support/executors/ul_stall_watchdog.cpp:577` | 0 | **探针（只打印，白名单可带；macos_thread_priority 开发文档 10.47 / 规划 D.1）**：一个 **1 ms 唤醒**的看门狗线程，记录**自己的迟到量**（log2 直方图 + max），并在可疑时**采样**：(a) 系统忙闲用 `host_statistics(HOST_CPU_LOAD_INFO)` 的**每毫秒增量**（不是 `load1`——它 60 s 平均、看不见 10 ms 事件）；(b) 本进程每条线程的 `run_state` 与 **CPU 增量**（`thread_extended_info` + `thread_identifier_info`）。★ 它存在的理由：**三种停顿（进程被挂起 / 阻塞在驱动 / CPU 被抢）留下的指纹完全相同**，而**只有第三类**是调度手段能治的；不知道是哪一类，任何杠杆决策都是盲投，P4 的负结果也只能被记录、无法被解释。判读（规划 D.1）：看门狗自己迟到 + 系统空闲 ⇒ **①被挂起**；迟到 + 系统忙 ⇒ **饱和**；准时 + 目标线程 CPU 冻结且 `WAITING/UNINTERRUPTIBLE` ⇒ **②驱动阻塞**；准时 + CPU 冻结且 `RUNNING`（可运行却没被调度）⇒ **③CPU 被抢**；CPU 在涨 ⇒ **活儿本身慢**。两把钥匙：`ENABLE_FLOW_PROBES` 编译 + 本变量非 0；关着只读一次环境变量（不建线程、不读时钟、不打印）。反向臂已实测：注入 20 ms 迟到必须出现在 max 上，丢掉读数会让单测 3 条断言变红（开发文档 10.47） |
| `OCUDU_SCHED_ATTR_QOS` | OFF | `utils/macos_compat/macos_compat.cpp:449` | 0 | **实验臂（改 macOS 调度，**不在**白名单，fail-closed）**：把 QoS 类**声明在线程属性上**（`pthread_attr_set_qos_class_np`），让关键线程**从第一条指令**就在目标档上。默认关 = 历史行为。★ 注意它与 `OCUDU_SCHED_POSIX_RT=1` **不能同时用**：只要那个 POSIX 调用还在（现在只剩对照臂才调用），attr 上声明的档**同样会被抹掉**（实测，开发文档 10.5）。默认已经跳过那个调用，所以这一臂现在才有意义 —— 它买的是「起跑那一刻就在 P 核」 |
| `OCUDU_UL_THREAD_CPU` | ? | `include/ocudu/support/executors/ul_pipeline_probe.h:3148` | 0 | **探针（只打印，白名单可带；macos_thread_priority 开发文档 10.31）**：每条线程在自己的 **slot 变化**处读一次**自己的**累计 CPU，把两次之间的差值记进本线程的 count/sum/max + 一个 log2 直方图（40 桶），关停时每线程打一行 `[ul_thread_cpu] thread=… slots=… mean=… p99.9<=… max=… -> declare computation >= …`。★ 它存在的理由：**P4（Mach 时间约束）要申报「每 period 需要多少 CPU」，唯一诚实的来源就是线程自己每 slot 烧掉多少** —— 而相位事件的 `tcpu=` 在池线程上是**结构性**的 `-`（工作窃取 ⇒ 开窗与关窗不是同一条线程，`attach_cpu_delta` 只认同线程基线），进程口径的 `cpu=` 又是全进程（窗口 1.3–1.8 ms 却记到 4.4–6.9 ms）。两把钥匙：`ENABLE_FLOW_PROBES` 编译 + 本变量非 0；关着只读一次环境变量就返回，**不读时钟、不注册、不打印**（交付腿逐字节不变）；开着每次地标一次 Mach 调用（为此加了窄接口 `this_thread_cpu_ns()`）。反向臂已实测：把「按 slot 变化记一笔」改成「每次调用记一笔」，单测 3 条断言变红（开发文档 10.31(1)） |
| `OCUDU_SCHED_POSIX_RT` | OFF | `utils/macos_compat/macos_compat.cpp:639` | 0 | **对照臂（改 macOS 调度，**不在**白名单，fail-closed）**：`=1` = **恢复历史行为**，即对实时意图线程调用 `pthread_setschedparam(SCHED_FIFO,prio)`。★ **不设它才是新默认**（2026-10-01 用户裁决）：实测 Darwin 上线程**要么**由 QoS 管、**要么**是显式调度，那个 POSIX 调用会把刚设好的 QoS 类**静默抹掉且不可恢复**（再设返回 EPERM）；默认跳过它以后，`[sched]` 回读 `eff=USER_INTERACTIVE`（真腿读数见开发文档 10.15 与本次裁决 10.16）。保留这个臂是为了能**在同一个二进制上**做 A/B 推翻默认，而不是靠重新编译 |
| `OCUDU_UL_INLINE_PUSCH` | ? | `lib/du/du_low/du_low_executor_mapper.cpp:263` | 0 | **交付形状的一部分（2026-10-05 采纳）**：把 PUSCH 链（时间-频率之后的 CE、均衡、解映射）**内联到产出网格的那条线程**上 ⇒ 网格→lane 的派发消失；**解码仍留在池**（实例数 = 配置的 `max_pusch_and_srs_concurrency` ✓，p288 那次把它一起降到 1 的事故已修）。★ 与 `OCUDU_UL_PACED_LANE` **互斥**（两者都要拥有 `pusch_executor` ⇒ 同时给会 `report_fatal_error` ✓，而不是静默取最后一个写入者）。★ 在 **gpu/融合 lane** 下它会把 **Metal 提交+等待一起搬到调用线程**（实测 680 µs 塞 500 µs 时隙 ⇒ rx 线程必然落后 ✗）⇒ 那里它是**诊断臂**、不是交付形状，横幅会明说这一句（计划文档 11.94） |
| `OCUDU_UL_INLINE_DECODE` | ? | `lib/du/du_low/du_low_executor_mapper.cpp:334` | 0 | **交付形状的一部分（2026-10-05 采纳）**：LLR→CRC 判决之间也无派发 ⇒ **IQ→CRC OK 全在一个线程上**（= 一个预留主体 ✓）。代价：一个 TB 的码块**串行**解码（`pusch_decoder_executor={}` ✓ 有意为之）—— 在 528 B（单码块）TB 上实测无差别 ✓，大 TB 上才有 ✗。与 `OCUDU_UL_INLINE_PUSCH` **独立**（回答不同问题：一个管到 LLR，一个管到 CRC） |
| `OCUDU_UL_HANDOFF_PROBE` | ? | `lib/support/executors/handoff_probe.cpp:27` | 0 | **探针（只打印，白名单可带）**：两个交接点的延迟直方图 —— `rx_to_ul`（网格压给上行执行器）与 `ul_to_lane`（PUSCH lane 派发），关停时打 `[ul_handoff]`（p50/p90/p99/p99.9/max/mean + `over4ms` 计数 + 32×8 µs 直方图）✓。两把钥匙：`ENABLE_FLOW_PROBES` 编译 + 本变量非 0；关着只读一次环境变量（一个可预测分支 ✓）。★ 它是把「合并 rx+UL 把交接从 9 µs 变成 1 µs」量出来的那件仪器（计划文档 11.6x） |
| `OCUDU_UL_LANE_GRID` | ? | `utils/macos_compat/macos_compat.cpp:1117` | 0 | **节拍记账 + 探针（只记录与打印，白名单可带）**：武装 lane 的时隙网格，关停时打 `[lane_grid]`（armed/re-armed/clamped/**late**/unarmed ✓ + **FRONTIER 交付滞后**分布 + 相对最好偏移的**绝对滞后**及其 32 个 1 s 窗口最小值 —— 后者是**棘轮探测器** ✓）。★ 它**本身不改变调度**：消费它的是 `OCUDU_UL_PACED_LANE`/`OCUDU_UL_PACED_COMMIT` 那条臂（默认关 ✓）⇒ 验收腿带着它无害（`run_leg.sh` 的标准 KNOBS 一直带 ✓）。★ 读法：`late` 是「网格时刻已经过去」的跳数 = 该臂的判词 ✓ |
| `OCUDU_UL_SLOT_GRID` | ? | `include/ocudu/support/executors/ul_pipeline_probe.h:592` | 0 | **探针（只记录与打印，白名单可带）**：每时隙记一次地标（CE / COMMIT）并打印 `[ul_slot_grid]`（拟合周期 + 残差的 p50/p95/p99/max + 前后半均值漂移 ✓）—— 用来把「抖动」与「漂移」分开 ✓。★ 它是白名单的一次**漏登记**（不是判断）：`fly_leg.sh` 的标准 KNOBS 每条腿都带它，而两条闸门都没列，于是**交付腿自己会被判 FAIL** ✗ —— 2026-10-05 在 p297 上跑闸门时发现并补上 ✓（教训：动过闸门就要拿一条已知好腿回测 ✓） |
| `OCUDU_UL_LANE_GRID_GAIN_SHIFT` | ? | `utils/macos_compat/macos_compat.cpp:942` | 0 | **修饰符**（只在 lane grid 开着时有意义）：网格对到达的增益，默认 `1/65536` 是**设计而非调参** —— 网格必须是到达的**时钟**、不是它的跟随器，否则 `late` 与滞后读数会被它自己吸收掉 ✗（1/64 时 100 µs 的滞后偏移只让网格动 1.5 µs） |
| `OCUDU_UL_RX_POLL_WAIT` | ? | `utils/macos_compat/macos_compat.cpp:828` | 0 | **改行为（不在白名单，fail-closed）**：接收侧的等待策略（轮询 vs 阻塞）。不设 = 交付形态 ✓；只在 Apple 上编进调用点 ✓ |
| `OCUDU_PHY_BLOCKING_WAIT` | ? | `apps/services/worker_manager/worker_manager.cpp:47` | 0 | **改行为（不在白名单，fail-closed）**：四个 lower-PHY worker 的等待策略 —— 不设 = lockfree 队列 + 10/50 µs 轮询（交付默认 ✓）；`=1` = locking 队列 + 条件变量唤醒（**零轮询**，代价是每次唤醒一次系统调用）。启动横幅打印 `Lower PHY worker wait: …`，所以腿自己能证明它拿到的是哪一支 ✓ |
| `OCUDU_UL_LANE_CONCURRENCY` | ? | `lib/du/du_low/du_low_executor_mapper.cpp:120` | 0 | **实验臂（不在白名单）**：覆盖 lane 的并发度（`max_pusch_and_srs_concurrency`）。`=1` = 把 lane **串行化**，用来把「只有一个 worker」与「跑在网格上」这两件事分开 ✓（第一轮带宽扫描把两者混在一起了） |
| `OCUDU_UL_PACED_LANE` | ? | `lib/du/du_low/du_low_executor_mapper.cpp:173` | 0 | **实验臂（不在白名单）**：把 PUSCH lane 放到它自己的**网格节拍线程**（`pusch_lane`，lead/band 见启动打印 ✓）上。与 `OCUDU_UL_INLINE_PUSCH` **互斥** ✓。配套声明：`OCUDU_SCHED_TIME_CONSTRAINT=pusch_lane=<period>/<computation>/<constraint>`（周期取**实测的 UL 时隙周期**，别假设 ✓） |
| `OCUDU_UL_PACED_COMMIT` | ? | `lib/phy/metal/ocudu_metal_burst.mm:70` | 0 | **实验臂（不在白名单）**：把 lane 的**提交**交给网格节拍线程（`lane_commit`）⇒ 提交**时刻**周期化，而 hop 不必在该线程上 ✓（提交只有一行 `[cb commit]`，实测 14–47 µs ✓） |
| `OCUDU_UL_PACED_LEAD_US` | ? | `lib/du/du_low/du_low_executor_mapper.cpp:180` | 0 | **修饰符**（只在 paced lane/commit 开着时有意义）：节拍线程的 lead（µs）✓ |
| `OCUDU_UL_PACED_WAIT_US` | ? | `lib/du/du_low/du_low_executor_mapper.cpp:181` | 0 | **修饰符**（只在 paced lane/commit 开着时有意义）：节拍线程的等待/band（µs）✓ |
| `OCUDU_SCHED_TIME_CONSTRAINT` | ? | `utils/macos_compat/macos_compat.cpp:148` | 0 | **已采纳为交付形状的一部分（2026-10-05），但只接受一个值**：`lower_phy_rx#0=1000/300/500` ✓（与上面两个 INLINE 开关一起构成 UL 延迟的交付形状；该线程实测 duty 16.4–17.7 %，声明 30 % ⇒ 1.7 倍余量 ✓）。语法：不设/`0` = **关**（默认，逐字节不变）｜`1`/`default` = **把 2026-09-01 那一臂原样复现**（每个实时意图 worker 拿到同一个 `1 ms/1 ms/1 ms`，含其作用域）✗ 不许｜`NAME=P/C/K[;NAME=…]` = **逐线程**微秒值，`NAME=*` 匹配所有 worker（**同名精确匹配优先于 `*`**，与书写顺序无关）。畸形请求**一律拒绝且不施用**：`constraint<computation` 是唯一被实测有害的形状（p50 793 µs / max 7.3 ms），`period<constraint` 自相矛盾。★ **代价是必然的：施加它就等于删掉该线程的 QoS 档**（Darwin 上两者双向互斥且不可逆，实测开发文档 10.29）—— 对 rx 线程这笔交易划算 ✓，对池线程**不划算** ✗（见下）。★ **三对独立配对的判决**（计划文档 11.91/11.95/11.96）：rx 线程声明使 **max −8…−24 %**、跨腿 max 离散度 **204 → 10 µs** ✓、最坏线程 CPU 窗口与 watchdog late max **减半** ✓，而 median/p95/p99 与运行内稳定性（最差窗口 1.2–1.4 %）都在噪声内 ✓；**池线程声明一律拒绝** ✗ —— cpu+inline 下池不在 UL 链上（声明只换来 DL 低尾劣化 **2.9 倍**：`below1ms/1k` 7.07 → 20.52、p1 1005 → 975 µs，UL 侧零收益 ✓）；gpu 下池=lane，但它**阻塞在 GPU 等待上，预留对它无效**（UL 侧仍零收益）而 DL 代价照旧 ✗。施加时每个被选中的线程打一行 `[sched_tc]`，且 `[sched]` 行多一个 `tc=` 字段（`tc=none` / `tc=1000/300/500us(duty=30%)` ✓）；`ps -M` 里这些线程读作 `PRI 97R` ⇒ 两套独立读数可互证 ✓ |

> ⚠ **验收腿的旋钮白名单**（`milestone_audit.sh` 的 `kNOB_ANY`/`kNOB_EQ` 与 `leg_gate.sh` 的 `KNOB_ANY`/`KNOB_EQ` **就是它**，两边逐字一致）。
> **任意值**（探针）：`OCUDU_METAL_GPU_TIME`、`OCUDU_UL_PHASE_SEGMENTS`、`OCUDU_UL_SLOT_TRACE`、`OCUDU_UL_TIMING_EVENTS`（2026-10-01 加入：只**打印**最慢的接收等待 / 迟到交接及其宿主墙钟与进程 CPU 增量，不改变任何交付决定；关着不读时钟、不打印，开着最多存 64 条事件 —— 见开发文档 6.240/6.241）、`OCUDU_SCHED_VERBOSE`（2026-10-01 加入：每个 worker 线程**回读一次**自己的 QoS/POSIX 档并打一行，只打印、不改调度；默认关时一个字都不打印 —— 见 `doc_chinese/macos_thread_priority/` 开发文档 10.5）、`OCUDU_UL_THREAD_CPU`（2026-10-01 加入：**每线程每 slot CPU 记账**，关停时每线程打一行；P4 的 `computation` 只能从这个读数来，因为相位事件的 `tcpu=` 在池线程上是结构性的 `-`。关着不读时钟、不注册、不打印 —— 见该目录开发文档 10.31）、`OCUDU_UL_HANDOFF_PROBE`（2026-10-05 加入：两个交接点的延迟直方图 + `over4ms` 计数，只打印；关着只读一次环境变量 —— 计划文档 11.6x）、`OCUDU_UL_LANE_GRID`（2026-10-05 加入：节拍记账与 `[lane_grid]` 报告（含棘轮探测器），**本身不改调度** —— 消费它的是默认关的 paced-lane/commit 臂 —— `run_leg.sh` 的标准 KNOBS 一直带着它；计划文档 11.8x）、`OCUDU_UL_SLOT_GRID`（2026-10-05 加入，**补的是一次漏登记而不是一次判断**：`fly_leg.sh` 的标准 KNOBS 每条腿都带它，两条闸门却都没列，于是**交付腿自己会被判 FAIL** ✗ —— 在 p297 上跑闸门时发现 ✓）。
> **视为「等于交付默认」**：`OCUDU_DFT_BATCH_SYMBOLS=14`、`OCUDU_DFT_OPEN_BLOCK=1`、`OCUDU_DFT_RELEASE_BLOCK=1`、`OCUDU_CE_LANE_ORDER=merged`、`OCUDU_DFT_BACKEND=vdsp`（2026-10-01 加入：Apple 上这就是不设它时的值）；**`OCUDU_UL_INLINE_PUSCH=1`、`OCUDU_UL_INLINE_DECODE=1`、`OCUDU_SCHED_TIME_CONSTRAINT=lower_phy_rx#0=1000/300/500`**（2026-10-05 加入：这三个一起**就是** UL 延迟的交付形状 —— IQ→CRC OK 全在一个线程上、该线程拿 30 % duty 的预留。三对独立配对实测：max −8…−24 % 且跨腿离散度 204 → 10 µs，median/p95/p99 与运行内稳定性在噪声内 ✓ —— 计划文档 11.99）。其余一律判 FAIL（**fail-closed**）。
> ⚠ **`OCUDU_SCHED_TIME_CONSTRAINT` 只接受上面那一个值** ✗：`=1`/`=default`（2026-09-01 那一臂）**不许**；**任何池线程**（`main_pool#*`）的声明也**不许** —— cpu+inline 下池不在 UL 链上（声明只换来 DL 低尾劣化 2.9 倍、UL 侧零收益），gpu 下池=lane 但阻塞在 GPU 等待上、预留无效而 DL 代价照旧（计划文档 11.95/11.96）。`OCUDU_PHY_BLOCKING_WAIT`、`OCUDU_UL_RX_POLL_WAIT` 同属**改行为**的旋钮：不在白名单，默认（不设）才是交付形态。
> `OCUDU_SCHED_POSIX_RT`（改 macOS 调度）与 `OCUDU_SCHED_ATTR_QOS` 同样**故意不**在白名单里（臂，fail-closed）；`OCUDU_DFT_BACKEND=generic` **故意不**在白名单里：那是一条 A/B **臂**——臂可以满足其余所有判据（p84 就是这样），闸门拦的就是它。
> 6.215 起交付车道的网格由 **host** 写，所以 `OCUDU_DFT_BATCH_SYMBOLS`/`OCUDU_DFT_OPEN_BLOCK`/`OCUDU_DFT_RELEASE_BLOCK` 对交付腿是 **MOOT**（那个引擎根本不在路上）；**最有力的交付腿是一个旋钮都不设**，白名单只是给「已经设了」的腿留出等于默认的写法。

## 3. 全部旋钮（自动生成）

| 旋钮 | 默认 | 范围 | 首次读取点 | 站点 | 模块 | 腿登记行 | 记录提及(次/文件) | 腿上出现过的值 |
|---|---|---|---|---|---|---|---|---|
| `OCUDU_CE_CACHE_DEBUG` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:3873` | 1 | `lib/phy/upper/signal_processors` | 0 | 2/1 | — |
| `OCUDU_CE_CFO_CARRY_HOST` | OFF | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:763` | 1 | `lib/phy/upper/signal_processors` | 0 | 14/5 | — |
| `OCUDU_CE_CFO_FUSED` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:730` | 1 | `lib/phy/upper/signal_processors` | 0 | 7/5 | — |
| `OCUDU_CE_CFO_REPEAT` | = 1 | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:978` | 1 | `lib/phy/upper/signal_processors` | 0 | 1/1 | — |
| `OCUDU_CE_CHAIN_MAP` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:4377` | 1 | `lib/phy/upper/signal_processors` | 0 | 4/3 | — |
| `OCUDU_CE_COMPUTE_UNITS` | = "all" | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_coreml_nn_engine.mm:582` | 1 | `lib/phy/upper/signal_processors` | 0 | 0/0 | — |
| `OCUDU_CE_CORR_BARRIER_AFTER` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:4527` | 2 | `lib/phy/upper/signal_processors` | 0 | 1/1 | — |
| `OCUDU_CE_CORR_CHECK` | OFF | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:502` | 1 | `lib/phy/upper/signal_processors` | 0 | 6/4 | — |
| `OCUDU_CE_CORR_DEV` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:468` | 1 | `lib/phy/upper/signal_processors` | 0 | 45/10 | — |
| `OCUDU_CE_CORR_FENCE` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:4524` | 1 | `lib/phy/upper/signal_processors` | 0 | 13/1 | — |
| `OCUDU_CE_CORR_FENCED` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:459` | 1 | `lib/phy/upper/signal_processors` | 0 | 22/7 | — |
| `OCUDU_CE_CORR_MERGED` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:775` | 1 | `lib/phy/upper/signal_processors` | 0 | 24/6 | — |
| `OCUDU_CE_CORR_PAIR` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:820` | 1 | `lib/phy/upper/signal_processors` | 0 | 14/3 | — |
| `OCUDU_CE_CORR_REPEAT` | = 1 | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:715` | 1 | `lib/phy/upper/signal_processors` | 0 | 10/4 | — |
| `OCUDU_CE_CORR_SEGMENT` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:4512` | 1 | `lib/phy/upper/signal_processors` | 0 | 6/2 | — |
| `OCUDU_CE_CORR_STANDALONE` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:4983` | 1 | `lib/phy/upper/signal_processors` | 0 | 6/2 | — |
| `OCUDU_CE_CORR_UNIFORM` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:929` | 1 | `lib/phy/upper/signal_processors` | 0 | 6/2 | — |
| `OCUDU_CE_CPU_CE` | ? | lib | `lib/phy/upper/channel_processors/pusch/pusch_demodulator_impl.cpp:41` | 2 | `lib/phy/upper/channel_processors` | 0 | 42/14 | — |
| `OCUDU_CE_CPU_INVERT` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.h:544` | 1 | `lib/phy/upper/signal_processors` | 0 | 21/9 | — |
| `OCUDU_CE_CPU_LS` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:476` | 1 | `lib/phy/upper/signal_processors` | 0 | 45/17 | — |
| `OCUDU_CE_DEBUG` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:2281` | 1 | `lib/phy/upper/signal_processors` | 0 | 1/1 | — |
| `OCUDU_CE_DEV_INVERT` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:5092` | 1 | `lib/phy/upper/signal_processors` | 0 | 26/10 | — |
| `OCUDU_CE_DEV_SIGMA2` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:1008` | 1 | `lib/phy/upper/signal_processors` | 0 | 34/11 | — |
| `OCUDU_CE_DEV_STATS` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:790` | 1 | `lib/phy/upper/signal_processors` | 0 | 17/7 | — |
| `OCUDU_CE_DEV_TA` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:841` | 1 | `lib/phy/upper/signal_processors` | 0 | 16/8 | — |
| `OCUDU_CE_DEV_Y` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:997` | 1 | `lib/phy/upper/signal_processors` | 0 | 38/12 | — |
| `OCUDU_CE_DFT_TIME` | OFF | test | `lib/phy/upper/signal_processors/channel_estimator/metal/test/port_channel_estimator_metal_mmse_unit_test.cpp:736` | 1 | `lib/phy/upper/signal_processors` | 0 | 1/1 | — |
| `OCUDU_CE_EDGE_CHECK` | OFF | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:513` | 1 | `lib/phy/upper/signal_processors` | 0 | 9/7 | — |
| `OCUDU_CE_EDGE_DIAG` | ? | test | `lib/phy/upper/signal_processors/channel_estimator/metal/test/port_channel_estimator_metal_mmse_unit_test.cpp:2751` | 1 | `lib/phy/upper/signal_processors` | 0 | 2/2 | — |
| `OCUDU_CE_EDGE_FUSE` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:615` | 1 | `lib/phy/upper/signal_processors` | 0 | 37/14 | — |
| `OCUDU_CE_EPRE_REPEAT` | = 1 | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:982` | 1 | `lib/phy/upper/signal_processors` | 0 | 0/0 | — |
| `OCUDU_CE_FD_HZ` | = 0.0 | test | `tests/integrationtests/phy/upper/channel_processors/pxsch_bler_test_factories.cpp:260` | 1 | `tests/integrationtests` | 0 | 0/0 | — |
| `OCUDU_CE_FUSED_BURST` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:1641` | 1 | `lib/phy/upper/signal_processors` | 0 | 20/7 | — |
| `OCUDU_CE_GPU_INVERT` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.h:540` | 1 | `lib/phy/upper/signal_processors` | 0 | 45/15 | — |
| `OCUDU_CE_HOLD_DEBUG` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:1524` | 6 | `lib/phy/upper/signal_processors` | 0 | 3/2 | — |
| `OCUDU_CE_HOLD_EXTRACTION` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:668` | 1 | `lib/phy/upper/signal_processors` | 0 | 22/8 | — |
| `OCUDU_CE_HOST_GRID` | OFF | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:735` | 1 | `lib/phy/upper/signal_processors` | 0 | 49/11 | — |
| `OCUDU_CE_HOST_SCALARS` | AUTO | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:646` | 1 | `lib/phy/upper/signal_processors` | 0 | 51/12 | — |
| `OCUDU_CE_HOST_Y_PADS` | OFF | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:871` | 1 | `lib/phy/upper/signal_processors` | 0 | 9/4 | — |
| `OCUDU_CE_INVERT_FIRST` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:3843` | 2 | `lib/phy/upper/signal_processors` | 0 | 17/7 | — |
| `OCUDU_CE_INV_BARRIERS` | = 0 | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:948` | 1 | `lib/phy/upper/signal_processors` | 0 | 15/7 | — |
| `OCUDU_CE_INV_REPEAT` | = 1 | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:936` | 1 | `lib/phy/upper/signal_processors` | 0 | 13/5 | — |
| `OCUDU_CE_K0A_RATIO_CHECK` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:2243` | 1 | `lib/phy/upper/signal_processors` | 0 | 7/4 | — |
| `OCUDU_CE_K0A_RATIO_DEV` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:520` | 1 | `lib/phy/upper/signal_processors` | 0 | 17/11 | — |
| `OCUDU_CE_LANE_ORDER` | = "merged" | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:1614` | 1 | `lib/phy/upper/signal_processors` | 0 | 90/29 | — |
| `OCUDU_CE_LSE_REPEAT` | = 1 | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:977` | 1 | `lib/phy/upper/signal_processors` | 0 | 2/1 | — |
| `OCUDU_CE_LS_CHECK` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:710` | 1 | `lib/phy/upper/signal_processors` | 0 | 20/8 | — |
| `OCUDU_CE_MATRIX_CACHE` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:94` | 1 | `lib/phy/upper/signal_processors` | 0 | 4/1 | — |
| `OCUDU_CE_NO_K4` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:2171` | 1 | `lib/phy/upper/signal_processors` | 0 | 11/7 | — |
| `OCUDU_CE_NV_CHECK` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:5418` | 1 | `lib/phy/upper/signal_processors` | 0 | 14/6 | — |
| `OCUDU_CE_NV_OVERRIDE` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:5473` | 1 | `lib/phy/upper/signal_processors` | 0 | 6/6 | — |
| `OCUDU_CE_NV_ROUTE` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/port_channel_estimator_average_impl.cpp:324` | 1 | `lib/phy/upper/signal_processors` | 0 | 5/3 | — |
| `OCUDU_CE_PAD_SENTINEL` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:4841` | 1 | `lib/phy/upper/signal_processors` | 0 | 3/2 | — |
| `OCUDU_CE_POWER_REPEAT` | = 1 | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:981` | 1 | `lib/phy/upper/signal_processors` | 0 | 2/2 | — |
| `OCUDU_CE_PP_CHECK` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:2129` | 2 | `lib/phy/upper/signal_processors` | 0 | 7/3 | — |
| `OCUDU_CE_PP_PERTURB` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:2206` | 2 | `lib/phy/upper/signal_processors` | 0 | 2/2 | — |
| `OCUDU_CE_REFINER_VERBOSE` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:4155` | 1 | `lib/phy/upper/signal_processors` | 0 | 2/2 | — |
| `OCUDU_CE_REFORMAT_REPEAT` | = 1 | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:965` | 1 | `lib/phy/upper/signal_processors` | 0 | 3/2 | — |
| `OCUDU_CE_RSRP_CHECK` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:2084` | 5 | `lib/phy/upper/signal_processors` | 0 | 20/9 | — |
| `OCUDU_CE_RSRP_ROUTE` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:5813` | 4 | `lib/phy/upper/signal_processors` | 0 | 3/1 | — |
| `OCUDU_CE_SIGMA2_CHECK` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:2186` | 1 | `lib/phy/upper/signal_processors` | 0 | 10/4 | — |
| `OCUDU_CE_SIGMA2_EPRE` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:885` | 1 | `lib/phy/upper/signal_processors` | 0 | 10/6 | — |
| `OCUDU_CE_SIGMA2_REPEAT` | = 1 | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:980` | 1 | `lib/phy/upper/signal_processors` | 0 | 1/1 | — |
| `OCUDU_CE_SMOOTH_REPEAT` | = 1 | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:979` | 1 | `lib/phy/upper/signal_processors` | 0 | 0/0 | — |
| `OCUDU_CE_SPLIT_TAIL` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:2329` | 1 | `lib/phy/upper/signal_processors` | 0 | 26/9 | — |
| `OCUDU_CE_TAIL_CPU` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:2327` | 2 | `lib/phy/upper/signal_processors` | 0 | 6/4 | — |
| `OCUDU_CE_TAIL_DEV` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:624` | 1 | `lib/phy/upper/signal_processors` | 0 | 21/8 | — |
| `OCUDU_CE_TAU_RMS_US` | = 0.37e-6 | test | `tests/integrationtests/phy/upper/channel_processors/pxsch_bler_test_factories.cpp:256` | 1 | `tests/integrationtests` | 0 | 0/0 | — |
| `OCUDU_CE_TA_CHAIN` | ? | test | `lib/phy/upper/signal_processors/channel_estimator/metal/test/port_channel_estimator_metal_mmse_unit_test.cpp:1182` | 1 | `lib/phy/upper/signal_processors` | 0 | 11/4 | — |
| `OCUDU_CE_TA_CHECK` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:1763` | 7 | `lib/phy/upper/signal_processors` | 0 | 8/4 | — |
| `OCUDU_CE_TA_ONLY` | ? | test | `lib/phy/upper/signal_processors/channel_estimator/metal/test/port_channel_estimator_metal_mmse_unit_test.cpp:1178` | 1 | `lib/phy/upper/signal_processors` | 0 | 0/0 | — |
| `OCUDU_CE_WAIT_TRACE` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:447` | 3 | `lib/phy/upper/signal_processors` | 0 | 14/7 | — |
| `OCUDU_CE_WEIGHTS_BARRIER` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:4591` | 1 | `lib/phy/upper/signal_processors` | 0 | 3/2 | — |
| `OCUDU_CE_WEIGHTS_TILE` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:916` | 1 | `lib/phy/upper/signal_processors` | 0 | 7/3 | — |
| `OCUDU_CE_WRAP_MAP` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:675` | 1 | `lib/phy/upper/signal_processors` | 0 | 6/5 | — |
| `OCUDU_CE_W_REPEAT` | = 1 | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:963` | 1 | `lib/phy/upper/signal_processors` | 0 | 3/2 | — |
| `OCUDU_CE_Y_CHECK` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:3142` | 1 | `lib/phy/upper/signal_processors` | 0 | 10/3 | — |
| `OCUDU_CE_Y_DIRECT` | ON | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:4233` | 1 | `lib/phy/upper/signal_processors` | 0 | 17/5 | — |
| `OCUDU_CE_Y_HASH` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_metal_mmse_impl.cpp:5451` | 1 | `lib/phy/upper/signal_processors` | 0 | 2/1 | — |
| `OCUDU_CORPUS_BINARY_STAMP` | ? | lib | `lib/phy/upper/channel_processors/pusch/pusch_processor_impl.cpp:866` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_D1_HANDED_BOUND` | OFF | lib | `lib/phy/metal/ocudu_metal_burst.mm:134` | 1 | `lib/phy/metal/ocudu_metal_burst.mm` | 0 | 7/3 | — |
| `OCUDU_DEMOD_DEFER_ENCODE` | ON | lib | `lib/phy/upper/channel_modulation/metal/demodulation_mapper_metal.cpp:200` | 1 | `lib/phy/upper/channel_modulation` | 0 | 10/3 | — |
| `OCUDU_DEPTH3_BUCKETS` | AUTO | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp:616` | 1 | `lib/phy/upper/channel_processors` | 0 | 35/10 | — |
| `OCUDU_DEPTH3_COMPUTE_UNITS` | = "cpu_ne" | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp:419` | 2 | `lib/phy/upper/channel_processors` | 0 | 26/13 | — |
| `OCUDU_DEPTH3_DOMAIN_GATE` | = "none" | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp:307` | 1 | `lib/phy/upper/channel_processors` | 0 | 25/6 | — |
| `OCUDU_DEPTH3_FALLBACK` | AUTO | apps | `apps/units/flexible_o_du/o_du_low/du_low_config_translator.cpp:218` | 2 | `apps/units` | 0 | 80/21 | — |
| `OCUDU_DEPTH3_FAST_LLR_THRESHOLD` | = 6 | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp:388` | 1 | `lib/phy/upper/channel_processors` | 0 | 1/1 | — |
| `OCUDU_DEPTH3_FAST_MODEL` | OFF | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp:384` | 1 | `lib/phy/upper/channel_processors` | 0 | 3/1 | — |
| `OCUDU_DEPTH3_GATE_REPORT` | OFF | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp:317` | 1 | `lib/phy/upper/channel_processors` | 0 | 4/2 | — |
| `OCUDU_DEPTH3_IGNORE_REPORTING_HEADS` | OFF | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp:323` | 1 | `lib/phy/upper/channel_processors` | 0 | 4/1 | — |
| `OCUDU_DEPTH3_MIN_PRB` | = 1 | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_input_plane.cpp:49` | 1 | `lib/phy/upper/channel_processors` | 0 | 25/8 | — |
| `OCUDU_DEPTH3_NARROW_MAX_PRB` | = 8 | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp:404` | 1 | `lib/phy/upper/channel_processors` | 0 | 2/1 | — |
| `OCUDU_DEPTH3_NARROW_MODEL` | OFF | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp:400` | 1 | `lib/phy/upper/channel_processors` | 0 | 3/1 | — |
| `OCUDU_DEPTH3_PREPARE_FULL_PLANE` | OFF | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp:369` | 1 | `lib/phy/upper/channel_processors` | 0 | 4/2 | — |
| `OCUDU_DEPTH3_PREPARE_ON_SYMBOL` | OFF | lib | `lib/phy/upper/uplink_processor_impl.cpp:98` | 1 | `lib/phy/upper/uplink_processor_impl.cpp` | 0 | 4/2 | — |
| `OCUDU_DEPTH3_SHARED_ENGINE` | ON | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_engine_cache.cpp:20` | 2 | `lib/phy/upper/channel_processors` | 0 | 13/1 | — |
| `OCUDU_DEPTH3_SHARED_SINR_CAL` | AUTO | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp:350` | 1 | `lib/phy/upper/channel_processors` | 0 | 2/2 | — |
| `OCUDU_DEPTH3_SINR` | OFF | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp:1863` | 1 | `lib/phy/upper/channel_processors` | 0 | 3/2 | — |
| `OCUDU_DEPTH3_TIMING` | OFF | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth3_receiver_impl.cpp:1698` | 1 | `lib/phy/upper/channel_processors` | 0 | 22/12 | — |
| `OCUDU_DEPTH4_COMPUTE_UNITS` | = "all" | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth4_decoder.cpp:128` | 2 | `lib/phy/upper/channel_processors` | 0 | 14/5 | — |
| `OCUDU_DEPTH4_DEBUG` | OFF | lib | `lib/phy/upper/channel_processors/pusch/pusch_codeblock_decoder.cpp:54` | 3 | `lib/phy/upper/channel_processors` | 0 | 13/3 | — |
| `OCUDU_DEPTH4_DUMP_DIR` | = "/tmp/depth4_dump" | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth4_decoder.cpp:238` | 2 | `lib/phy/upper/channel_processors` | 0 | 7/2 | — |
| `OCUDU_DEPTH4_MODEL` | OFF | lib | `lib/phy/upper/channel_processors/pusch/pusch_depth4_decoder.cpp:106` | 1 | `lib/phy/upper/channel_processors` | 0 | 32/4 | — |
| `OCUDU_DEPTH4_SAMPLE` | = 1 | lib | `lib/phy/upper/channel_processors/pusch/pusch_codeblock_decoder.cpp:130` | 2 | `lib/phy/upper/channel_processors` | 0 | 2/2 | — |
| `OCUDU_DEPTH4_STARTUP_GRACE_S` | = 30 | lib | `lib/phy/upper/channel_processors/pusch/pusch_codeblock_decoder.cpp:47` | 1 | `lib/phy/upper/channel_processors` | 0 | 9/4 | — |
| `OCUDU_DFT_BACKEND` | = "vdsp" | lib | `lib/phy/generic_functions/generic_functions_factories.cpp:201` | 1 | `lib/phy/generic_functions/generic_functions_factories.cpp` | 0 | 45/7 | — |
| `OCUDU_DFT_BACKEND_QUEUE` | OFF | lib | `lib/phy/generic_functions/metal/ocudu_dft_metal_engine.mm:1775` | 1 | `lib/phy/generic_functions/metal` | 0 | 13/5 | — |
| `OCUDU_DFT_BATCH_SYMBOLS` | AUTO | lib | `lib/phy/generic_functions/metal/ocudu_dft_metal_engine.mm:108` | 1 | `lib/phy/generic_functions/metal` | 0 | 45/10 | — |
| `OCUDU_DFT_GRID_AUDIT` | OFF | lib | `lib/phy/lower/modulation/ofdm_demodulator_impl.cpp:167` | 2 | `lib/phy/lower/modulation` | 0 | 2/2 | — |
| `OCUDU_DFT_OPEN_BLOCK` | ON | lib | `lib/phy/generic_functions/metal/ocudu_dft_metal_engine.mm:1201` | 2 | `lib/phy/generic_functions/metal` | 0 | 34/14 | — |
| `OCUDU_DFT_PIPELINE_DEPTH` | ? | lib | `lib/phy/lower/modulation/ofdm_demodulator_impl.cpp:589` | 1 | `lib/phy/lower/modulation` | 0 | 18/6 | — |
| `OCUDU_DFT_RELEASE_BLOCK` | ON | include | `include/ocudu/phy/phy_pipeline_grid_ready.h:295` | 1 | `include/ocudu` | 0 | 74/13 | — |
| `OCUDU_DFT_RELEASE_TOKENS_EARLY` | ON | lib | `lib/phy/generic_functions/metal/ocudu_dft_metal_engine.mm:1278` | 1 | `lib/phy/generic_functions/metal` | 0 | 18/7 | — |
| `OCUDU_DFT_STAGE_INPUT` | OFF | lib | `lib/phy/generic_functions/metal/ocudu_dft_metal_engine.mm:1602` | 2 | `lib/phy/generic_functions/metal` | 0 | 16/4 | — |
| `OCUDU_DFT_WAIT_PER_SLOT` | OFF | lib | `lib/phy/lower/modulation/ofdm_demodulator_impl.cpp:160` | 1 | `lib/phy/lower/modulation` | 0 | 7/2 | — |
| `OCUDU_EQ_DEFER_ENCODE` | ON | lib | `lib/phy/upper/channel_processors/metal/ocudu_equalizer_metal_engine.mm:2134` | 5 | `lib/phy/upper/channel_processors` | 0 | 42/15 | — |
| `OCUDU_EQ_DEV_TABLES` | ON | lib | `lib/phy/upper/channel_processors/metal/ocudu_equalizer_metal_engine.mm:463` | 1 | `lib/phy/upper/channel_processors` | 0 | 4/3 | — |
| `OCUDU_EQ_DIRECT_GRID` | ON | lib | `lib/phy/upper/channel_processors/metal/ocudu_equalizer_metal_engine.mm:1466` | 1 | `lib/phy/upper/channel_processors` | 0 | 9/4 | — |
| `OCUDU_EQ_GATHER` | ON | lib | `lib/phy/upper/channel_processors/metal/channel_equalizer_metal_factory.cpp:124` | 1 | `lib/phy/upper/channel_processors` | 0 | 18/2 | — |
| `OCUDU_EQ_TABLE_CHECK` | ? | lib | `lib/phy/upper/channel_processors/metal/ocudu_equalizer_metal_engine.mm:1282` | 1 | `lib/phy/upper/channel_processors` | 0 | 5/3 | — |
| `OCUDU_GPU_STRICT` | ? | include | `include/ocudu/phy/phy_pipeline_strict.h:33` | 1 | `include/ocudu` | 0 | 26/12 | — |
| `OCUDU_HANDOFF_ADDR` | ? | test | `lib/phy/upper/channel_processors/metal/test/eq_handoff_probe.cpp:155` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_HANDOFF_DM_DEFER` | ? | test | `lib/phy/upper/channel_processors/metal/test/eq_handoff_probe.cpp:233` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_HANDOFF_EQ_DEFER` | ? | test | `lib/phy/upper/channel_processors/metal/test/eq_handoff_probe.cpp:232` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_HANDOFF_RE` | = 204 | test | `lib/phy/upper/channel_processors/metal/test/eq_handoff_probe.cpp:225` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_HANDOFF_ROUNDS` | = 3 | test | `lib/phy/upper/channel_processors/metal/test/eq_handoff_probe.cpp:228` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_HANDOFF_SYMBOLS` | = 12 | test | `lib/phy/upper/channel_processors/metal/test/eq_handoff_probe.cpp:226` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_HANDOFF_THREADS` | = 1 | test | `lib/phy/upper/channel_processors/metal/test/eq_handoff_probe.cpp:227` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_HANDOFF_WIDE` | ? | test | `lib/phy/upper/channel_processors/metal/test/eq_handoff_probe.cpp:231` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_HELENA_DMRS_DUMP` | ? | lib | `lib/phy/upper/signal_processors/pusch/dmrs_pusch_estimator_impl.cpp:132` | 1 | `lib/phy/upper/signal_processors` | 0 | 1/1 | — |
| `OCUDU_HELENA_DUMP_DIR` | OFF | lib | `lib/phy/upper/channel_processors/pusch/pusch_decoder_impl.cpp:521` | 5 | `lib/phy/upper/channel_processors` | 0 | 48/14 | — |
| `OCUDU_HELENA_FORCE_NN` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/port_channel_estimator_helena_impl.cpp:143` | 1 | `lib/phy/upper/signal_processors` | 0 | 2/2 | — |
| `OCUDU_INV_MEMNONE` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:3553` | 1 | `lib/phy/upper/signal_processors` | 0 | 4/3 | — |
| `OCUDU_INV_RL` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:3557` | 1 | `lib/phy/upper/signal_processors` | 0 | 21/9 | — |
| `OCUDU_INV_SYSTEMS` | = 4 | test | `lib/phy/upper/signal_processors/channel_estimator/metal/test/port_channel_estimator_metal_mmse_unit_test.cpp:1490` | 1 | `lib/phy/upper/signal_processors` | 0 | 1/1 | — |
| `OCUDU_INV_TGX` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:3516` | 1 | `lib/phy/upper/signal_processors` | 0 | 10/8 | — |
| `OCUDU_INV_TGY` | = 16 | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:3517` | 1 | `lib/phy/upper/signal_processors` | 0 | 2/2 | — |
| `OCUDU_L1_CLAIM_ONLY` | OFF | test | `lib/phy/upper/channel_processors/metal/test/ul_chain_replay.cpp:1494` | 1 | `lib/phy/upper/channel_processors` | 0 | 2/2 | — |
| `OCUDU_L1_CONSUMER_SLOT_SKEW` | = 0 | test | `lib/phy/upper/channel_processors/metal/test/ul_chain_replay.cpp:917` | 1 | `lib/phy/upper/channel_processors` | 0 | 1/1 | — |
| `OCUDU_L1_DROP_CONSUMER_WAIT` | OFF | test | `lib/phy/upper/channel_processors/metal/test/ul_chain_replay.cpp:905` | 1 | `lib/phy/upper/channel_processors` | 0 | 1/1 | — |
| `OCUDU_L1_DROP_MISS_WAIT` | OFF | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:258` | 1 | `lib/phy/upper/signal_processors` | 0 | 3/2 | — |
| `OCUDU_L1_HOST_FIRST` | OFF | test | `lib/phy/upper/channel_processors/metal/test/ul_chain_replay.cpp:1479` | 1 | `lib/phy/upper/channel_processors` | 0 | 1/1 | — |
| `OCUDU_LANE_ABLATE` | OFF | lib | `lib/phy/metal/ocudu_metal_burst.mm:544` | 3 | `lib/phy/metal/ocudu_metal_burst.mm` | 0 | 118/13 | — |
| `OCUDU_LANE_ABLATE_EVERY` | ? | lib | `lib/phy/metal/ocudu_metal_burst.mm:549` | 3 | `lib/phy/metal/ocudu_metal_burst.mm` | 0 | 21/7 | — |
| `OCUDU_LANE_ABLATE_FENCE` | OFF | lib | `lib/phy/metal/ocudu_metal_burst.mm:813` | 1 | `lib/phy/metal/ocudu_metal_burst.mm` | 0 | 5/2 | — |
| `OCUDU_LANE_ABLATE_STAGE` | OFF | lib | `lib/phy/metal/ocudu_metal_burst.mm:378` | 1 | `lib/phy/metal/ocudu_metal_burst.mm` | 0 | 30/9 | — |
| `OCUDU_LANE_DIAG_SPLIT` | ? | lib | `lib/phy/metal/ocudu_metal_burst.mm:1171` | 1 | `lib/phy/metal/ocudu_metal_burst.mm` | 0 | 29/7 | — |
| `OCUDU_LANE_FUSE_EQDEMOD` | ON | lib | `lib/phy/upper/channel_processors/pusch/pusch_demodulator_impl.cpp:341` | 1 | `lib/phy/upper/channel_processors` | 0 | 34/7 | — |
| `OCUDU_LANE_SPLIT_CB` | OFF | lib | `lib/phy/metal/ocudu_metal_burst.mm:882` | 1 | `lib/phy/metal/ocudu_metal_burst.mm` | 0 | 3/2 | — |
| `OCUDU_LA_LOG_EVERY` | = 100 | lib | `lib/scheduler/ue_context/ue_link_adaptation_controller.cpp:185` | 1 | `lib/scheduler` | 0 | 13/4 | — |
| `OCUDU_LDPC_DUMP` | OFF | lib | `lib/phy/upper/channel_coding/ldpc/ldpc_decode_dump.cpp:25` | 1 | `lib/phy/upper/channel_coding` | 0 | 7/3 | — |
| `OCUDU_LDPC_DUMP_COUNT` | ? | lib | `lib/phy/upper/channel_coding/ldpc/ldpc_decode_dump.cpp:36` | 1 | `lib/phy/upper/channel_coding` | 0 | 1/1 | — |
| `OCUDU_LDPC_DUMP_ITERS` | ? | lib | `lib/phy/upper/channel_coding/ldpc/ldpc_decode_dump.cpp:33` | 1 | `lib/phy/upper/channel_coding` | 0 | 3/2 | — |
| `OCUDU_LDPC_MAX_ITERATIONS` | = 0 | lib | `lib/phy/upper/channel_coding/ldpc/ldpc_decoder_impl.cpp:77` | 1 | `lib/phy/upper/channel_coding` | 0 | 3/2 | — |
| `OCUDU_METAL_GPU_TIME` | OFF | lib | `lib/phy/metal/ocudu_metal_queue.mm:327` | 2 | `lib/phy/metal/ocudu_metal_queue.mm` | 0 | 160/34 | — |
| `OCUDU_MMSE_DEBUG` | ? | lib | `lib/phy/upper/signal_processors/channel_estimator/metal/ocudu_metal_mmse_engine.mm:472` | 2 | `lib/phy/upper/signal_processors` | 0 | 21/7 | — |
| `OCUDU_PHY_BLOCKING_WAIT` | ? | apps | `apps/services/worker_manager/worker_manager.cpp:47` | 1 | `apps/services` | 0 | 5/1 | — |
| `OCUDU_PROBE_GAPPED` | ? | test | `lib/phy/upper/channel_processors/metal/test/metal_chain_probe.cpp:265` | 1 | `lib/phy/upper/channel_processors` | 0 | 8/2 | — |
| `OCUDU_PROBE_ITERS` | = 20 | test | `lib/phy/upper/channel_processors/metal/test/metal_chain_probe.cpp:74` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_PROBE_K` | = 7 | test | `lib/phy/upper/channel_processors/metal/test/metal_chain_probe.cpp:73` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_PROBE_LAYERS` | = 1 | test | `lib/phy/upper/channel_processors/metal/test/metal_chain_probe.cpp:75` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_PROBE_PORTS` | = 1 | test | `lib/phy/upper/channel_processors/metal/test/metal_chain_probe.cpp:76` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_PROBE_RE` | = 1272 | test | `lib/phy/upper/channel_processors/metal/test/metal_chain_probe.cpp:71` | 2 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_PROBE_SYMBOLS` | = 14 | test | `lib/phy/upper/channel_processors/metal/test/metal_chain_probe.cpp:72` | 1 | `lib/phy/upper/channel_processors` | 0 | 0/0 | — |
| `OCUDU_PUSCH_DEFERRED_GROUP` | ? | lib | `lib/phy/upper/channel_processors/pusch/pusch_demodulator_impl.cpp:448` | 2 | `lib/phy/upper/channel_processors` | 0 | 9/5 | — |
| `OCUDU_PUSCH_FORCE_SERIAL` | OFF | lib | `lib/phy/upper/channel_processors/pusch/pusch_demodulator_impl.cpp:303` | 2 | `lib/phy/upper/channel_processors` | 0 | 7/4 | — |
| `OCUDU_RECEIVER_PROBE` | ? | lib | `lib/phy/upper/channel_processors/pusch/pusch_processor_impl.cpp:117` | 1 | `lib/phy/upper/channel_processors` | 0 | 11/4 | — |
| `OCUDU_REPLAY_CSV` | ? | test | `lib/phy/upper/channel_processors/metal/test/ul_chain_replay.cpp:131` | 1 | `lib/phy/upper/channel_processors` | 0 | 5/2 | — |
| `OCUDU_REPLAY_DEC_ITERATIONS` | ? | test | `lib/phy/upper/channel_processors/metal/test/ul_chain_replay.cpp:154` | 1 | `lib/phy/upper/channel_processors` | 0 | 17/6 | — |
| `OCUDU_REPLAY_MODEL` | ? | test | `lib/phy/upper/channel_processors/metal/test/ul_chain_replay.cpp:1405` | 1 | `lib/phy/upper/channel_processors` | 0 | 18/11 | — |
| `OCUDU_REPLAY_PREPARE` | ? | test | `lib/phy/upper/channel_processors/metal/test/ul_chain_replay.cpp:1787` | 1 | `lib/phy/upper/channel_processors` | 0 | 1/1 | — |
| `OCUDU_REPLAY_RECEIVER` | ? | test | `lib/phy/upper/channel_processors/metal/test/ul_chain_replay.cpp:1349` | 3 | `lib/phy/upper/channel_processors` | 0 | 12/6 | — |
| `OCUDU_REPLAY_REPORTING` | ? | test | `lib/phy/upper/channel_processors/metal/test/ul_chain_replay.cpp:1413` | 1 | `lib/phy/upper/channel_processors` | 0 | 2/1 | — |
| `OCUDU_REPLAY_TRACE` | ? | test | `lib/phy/upper/channel_processors/metal/test/ul_chain_replay.cpp:372` | 3 | `lib/phy/upper/channel_processors` | 0 | 3/3 | — |
| `OCUDU_SCHED_ATTR_QOS` | OFF | utils | `utils/macos_compat/macos_compat.cpp:449` | 1 | `utils/macos_compat` | 0 | 10/4 | — |
| `OCUDU_SCHED_POSIX_RT` | OFF | utils | `utils/macos_compat/macos_compat.cpp:639` | 1 | `utils/macos_compat` | 0 | 17/5 | — |
| `OCUDU_SCHED_TIME_CONSTRAINT` | ? | utils | `utils/macos_compat/macos_compat.cpp:148` | 1 | `utils/macos_compat` | 0 | 26/5 | — |
| `OCUDU_SCHED_VERBOSE` | OFF | lib | `lib/support/scheduling/thread_sched_snapshot.cpp:227` | 1 | `lib/support` | 0 | 21/4 | — |
| `OCUDU_UL_CAPTURE_VERBOSE` | ? | lib | `lib/phy/upper/channel_processors/pusch/ul_capture.cpp:168` | 1 | `lib/phy/upper/channel_processors` | 0 | 3/2 | — |
| `OCUDU_UL_DUMP` | ? | lib | `lib/phy/upper/channel_processors/pusch/ul_capture.cpp:35` | 2 | `lib/phy/upper/channel_processors` | 0 | 287/37 | — |
| `OCUDU_UL_DUMP_COUNT` | = 8 | lib | `lib/phy/upper/channel_processors/pusch/ul_capture.cpp:41` | 1 | `lib/phy/upper/channel_processors` | 0 | 62/18 | — |
| `OCUDU_UL_DUMP_LLR` | OFF | lib | `lib/phy/upper/channel_processors/pusch/ul_capture.cpp:349` | 2 | `lib/phy/upper/channel_processors` | 0 | 51/17 | — |
| `OCUDU_UL_DUMP_MAX_RB` | = 0 | lib | `lib/phy/upper/channel_processors/pusch/ul_capture.cpp:56` | 1 | `lib/phy/upper/channel_processors` | 0 | 7/5 | — |
| `OCUDU_UL_DUMP_MIN_RB` | = 0 | lib | `lib/phy/upper/channel_processors/pusch/ul_capture.cpp:72` | 1 | `lib/phy/upper/channel_processors` | 0 | 16/5 | — |
| `OCUDU_UL_DUMP_RV` | ALL | lib | `lib/phy/upper/channel_processors/pusch/ul_capture.cpp:85` | 1 | `lib/phy/upper/channel_processors` | 0 | 25/8 | — |
| `OCUDU_UL_DUMP_TD` | ? | lib | `lib/phy/lower/processors/uplink/puxch/puxch_processor_impl.cpp:33` | 2 | `lib/phy/lower/processors` | 0 | 25/12 | — |
| `OCUDU_UL_DUMP_TD_SLOTS` | = 4 | lib | `lib/phy/lower/processors/uplink/puxch/puxch_processor_impl.cpp:43` | 1 | `lib/phy/lower/processors` | 0 | 3/3 | — |
| `OCUDU_UL_HANDOFF_PROBE` | ? | lib | `lib/support/executors/handoff_probe.cpp:27` | 1 | `lib/support` | 0 | 4/1 | — |
| `OCUDU_UL_INLINE_DECODE` | ? | lib | `lib/du/du_low/du_low_executor_mapper.cpp:334` | 1 | `lib/du` | 0 | 4/2 | — |
| `OCUDU_UL_INLINE_PUSCH` | ? | lib | `lib/du/du_low/du_low_executor_mapper.cpp:263` | 1 | `lib/du` | 0 | 7/2 | — |
| `OCUDU_UL_LANE_CONCURRENCY` | ? | lib | `lib/du/du_low/du_low_executor_mapper.cpp:120` | 1 | `lib/du` | 0 | 5/1 | — |
| `OCUDU_UL_LANE_GRID` | ? | utils | `utils/macos_compat/macos_compat.cpp:1117` | 1 | `utils/macos_compat` | 0 | 15/4 | — |
| `OCUDU_UL_LANE_GRID_GAIN_SHIFT` | ? | utils | `utils/macos_compat/macos_compat.cpp:942` | 1 | `utils/macos_compat` | 0 | 1/1 | — |
| `OCUDU_UL_LANE_GRID_LEAD_US` | = 200 | utils | `utils/macos_compat/macos_compat.cpp:1123` | 1 | `utils/macos_compat` | 0 | 2/1 | — |
| `OCUDU_UL_PACED_COMMIT` | ? | lib | `lib/phy/metal/ocudu_metal_burst.mm:70` | 2 | `lib/phy/metal/ocudu_metal_burst.mm` | 0 | 12/5 | — |
| `OCUDU_UL_PACED_COMMIT_LEAD_US` | = 0 | lib | `lib/phy/metal/ocudu_metal_burst.mm:83` | 1 | `lib/phy/metal/ocudu_metal_burst.mm` | 0 | 0/0 | — |
| `OCUDU_UL_PACED_COMMIT_THREADS` | = 1 | lib | `lib/phy/metal/ocudu_metal_burst.mm:85` | 1 | `lib/phy/metal/ocudu_metal_burst.mm` | 0 | 0/0 | — |
| `OCUDU_UL_PACED_COMMIT_WAIT_US` | AUTO | lib | `lib/phy/metal/ocudu_metal_burst.mm:84` | 1 | `lib/phy/metal/ocudu_metal_burst.mm` | 0 | 0/0 | — |
| `OCUDU_UL_PACED_LANE` | ? | lib | `lib/du/du_low/du_low_executor_mapper.cpp:173` | 4 | `lib/du` | 0 | 6/1 | — |
| `OCUDU_UL_PACED_LEAD_US` | ? | lib | `lib/du/du_low/du_low_executor_mapper.cpp:180` | 3 | `lib/du` | 0 | 1/1 | — |
| `OCUDU_UL_PACED_THREADS` | = 1 | lib | `lib/du/du_low/du_low_executor_mapper.cpp:186` | 1 | `lib/du` | 0 | 7/1 | — |
| `OCUDU_UL_PACED_WAIT_US` | ? | lib | `lib/du/du_low/du_low_executor_mapper.cpp:181` | 3 | `lib/du` | 0 | 4/1 | — |
| `OCUDU_UL_PHASE_INTERIOR` | OFF | include | `include/ocudu/support/executors/ul_pipeline_probe.h:1182` | 1 | `include/ocudu` | 0 | 3/2 | — |
| `OCUDU_UL_PHASE_SEGMENTS` | OFF | include | `include/ocudu/support/executors/ul_pipeline_probe.h:3076` | 1 | `include/ocudu` | 0 | 135/27 | — |
| `OCUDU_UL_REPLAY_NO_EVM` | ? | test | `lib/phy/upper/channel_processors/metal/test/ul_chain_replay.cpp:1288` | 1 | `lib/phy/upper/channel_processors` | 0 | 13/4 | — |
| `OCUDU_UL_RX_HALF_SLOT` | OFF | apps | `apps/units/flexible_o_du/split_8/helpers/ru_sdr_config_translator.cpp:107` | 1 | `apps/units` | 0 | 10/3 | — |
| `OCUDU_UL_RX_POLL_WAIT` | ? | utils | `utils/macos_compat/macos_compat.cpp:828` | 1 | `utils/macos_compat` | 0 | 8/4 | — |
| `OCUDU_UL_SLOT_GRID` | ? | include | `include/ocudu/support/executors/ul_pipeline_probe.h:592` | 1 | `include/ocudu` | 0 | 7/3 | — |
| `OCUDU_UL_SLOT_TRACE` | OFF | include | `include/ocudu/support/executors/ul_pipeline_probe.h:1644` | 1 | `include/ocudu` | 0 | 44/15 | — |
| `OCUDU_UL_STABILITY_WINDOWS` | OFF | include | `include/ocudu/support/executors/ul_pipeline_probe.h:2194` | 1 | `include/ocudu` | 0 | 7/4 | — |
| `OCUDU_UL_STALE_US` | OFF | include | `include/ocudu/support/executors/ul_pipeline_probe.h:3307` | 1 | `include/ocudu` | 0 | 4/3 | — |
| `OCUDU_UL_THREAD_CPU` | ? | include | `include/ocudu/support/executors/ul_pipeline_probe.h:3148` | 1 | `include/ocudu` | 0 | 7/2 | — |
| `OCUDU_UL_TIMING_EVENTS` | OFF | include | `include/ocudu/support/executors/ul_pipeline_probe.h:1678` | 1 | `include/ocudu` | 0 | 34/9 | — |
| `OCUDU_UL_WATCHDOG` | ? | lib | `lib/support/executors/ul_stall_watchdog.cpp:577` | 1 | `lib/support` | 0 | 4/1 | — |
| `OCUDU_USRSCTP_MODE` | ? | lib | `lib/gateways/sctp_socket_usrsctp.cpp:118` | 1 | `lib/gateways` | 0 | 2/1 | — |

### 3.1 没有腿登记行、也没有记录提及：24 个（本次无 leg 日志，不能据此判退役）

* **离线/测试臂 17 个**（首个读取点在 `test/`）——它们本来就不上空口，没有腿、没有记录是**正常**的：

```
OCUDU_CE_FD_HZ
OCUDU_CE_TAU_RMS_US
OCUDU_CE_TA_ONLY
OCUDU_HANDOFF_ADDR
OCUDU_HANDOFF_DM_DEFER
OCUDU_HANDOFF_EQ_DEFER
OCUDU_HANDOFF_RE
OCUDU_HANDOFF_ROUNDS
OCUDU_HANDOFF_SYMBOLS
OCUDU_HANDOFF_THREADS
OCUDU_HANDOFF_WIDE
OCUDU_PROBE_ITERS
OCUDU_PROBE_K
OCUDU_PROBE_LAYERS
OCUDU_PROBE_PORTS
OCUDU_PROBE_RE
OCUDU_PROBE_SYMBOLS
```

* ★ **落在交付代码里的 7 个 = 本次无日志、也未被记录提及（可能是新仪器，不能判退役；读注释/历史提交）**：

```
OCUDU_CE_COMPUTE_UNITS
OCUDU_CE_EPRE_REPEAT
OCUDU_CE_SMOOTH_REPEAT
OCUDU_CORPUS_BINARY_STAMP
OCUDU_UL_PACED_COMMIT_LEAD_US
OCUDU_UL_PACED_COMMIT_THREADS
OCUDU_UL_PACED_COMMIT_WAIT_US
```

## 4. 深度-3 AI 接收机（2026-12-30 按当前代码核对）

> 本节是人工判读，自动清单见 §3。旧版本里把「`OCUDU_DEPTH3_FALLBACK` 未设」当成运行在回退开、把域门和
> 旧的 E4 模型当成当前默认的表述，已不能代表当前 `npu` 运行口径：以 §4.3/§4.4 为准。源码级 fallback 默认仍在
> （不经过 `npu` translator 时），见 §4.3。历史测量和已移除模型保留在 git 历史与设计记录中。

### 4.1 当前默认运行口径

- `--expert_phy.phy_pipeline npu` 隐含 `receiver=ai`；若环境没有显式给
  `OCUDU_DEPTH3_FALLBACK`，translator 会把它设为 `none`，即 **PURE**：不调用经典估计器，也不回退经典链。
  显式环境永远优先，不会被覆盖。
- 当前代码级默认是：`OCUDU_DEPTH3_DOMAIN_GATE=none`、`--expert_phy.depth3_startup_grace_s=0`、
  `OCUDU_DEPTH3_MIN_PRB=1`、默认模型覆盖 Qm={2,4,6,8}。因此，**策略性拒收默认关闭**，正常 PUSCH reception
  一律由 AI 计算。剩下的缺模型、输入平面无法组装、Core ML forward 失败、无数据 RE/无 DMRS context 等属于
  **物理失败**；在 PURE 下它们直接体现为最终 CRC-KO。
- 性能比较以**最终 CRC-KO**（以及 ping/延迟）为准；不再要求 AI reception 覆盖率/拒绝率统计或持久化。
  现有 degradation counters 只作为诊断（2026-12-30 用户口径）。
- `OCUDU_DEPTH3_COMPUTE_UNITS` 未设置时 receiver 强制 `cpu_ne`；显式 `all` 允许 Core ML 自行选择；
  `cpu_gpu`/`cpu` 被拒绝并改回 `cpu_ne`。启动日志里的 `requested` 只表示请求档位，不声称实际放置。
- `OCUDU_CE_HOST_SCALARS` 当前是消费方相关默认（`AUTO`）：真正的默认由工厂传入（融合 gpu lane 不读 host
  scalars，AI arm 与 CPU-equalizer 路径读）；环境变量只是显式 A/B 覆盖。旧文档把它当作无条件默认 ON/OFF 都已不正确。

### 4.2 命令行（`--expert_phy.*`）

| 选项 | 当前取值 / 默认 | 说明 |
|---|---|---|
| `phy_pipeline` | 默认 `auto`；可取 `auto` / `cpu` / `cpu_gpu` / `gpu` / `npu` | 当前 `npu` = AI depth-3 receiver，且按上一节进入 PURE；`gpu` 只能配 classic，`gpu + ai` 已退役。 |
| `pusch_receiver_backend` | `auto`（跟模式）/ `classic` / `ai` | `npu` 只接受 `auto`/`ai`；`cpu`/`cpu_gpu`/`gpu` 配 `ai` 被 validator 拒绝；`ai` 无可用模型时启动报告 `AI ARM INACTIVE`，输出是经典结果。 |
| `pusch_receiver_model` | 缺省 = 构建默认 `.mlmodelc` | 路径必须存在；只接受编译后的 `.mlmodelc` 目录，不解析 `.mlpackage`。 |
| `pusch_receiver_model_qpsk` / `_16qam` / `_64qam` / `_256qam` | 缺省空 | 按调制槽；槽优先于 `pusch_receiver_model`；槽/产物声明的调制不匹配在绑定时拒绝。 |
| `pusch_reporting_source` | `classic`（默认）/ `net` | `net` 需要 AI receiver；PURE 下 receiver 会强制改到 `net`。公共默认仍是 `classic`，不应把 `net` 当成所有模式默认。 |
| `depth3_startup_grace_s` | `0` | 大于 0 时，绑定后的宽限期内每个 reception 都不计算而走策略性降级（PURE 下擦除）。它是显式策略门，不是当前验收形态。 |

### 4.3 环境变量（当前代码）

| 变量 | 当前默认 / 有效默认 | 说明 |
|---|---|---|
| `OCUDU_DEPTH3_COMPUTE_UNITS` | `cpu_ne` | 未设置时 receiver 强制 `cpu_ne`；`all` 可显式选择；`cpu_gpu`/`cpu` 被拒并改回 `cpu_ne`。 |
| `OCUDU_DEPTH3_FALLBACK` | `AUTO`（npu→`none`；不经过 npu 翻译时源码默认回退开） | `none`/首字符 `n`/`N`/`0` = PURE；其他值 = 回退开。PURE 会把 `reporting_source` 强制为 `net`，并把 `domain_gate=estimator` 改为 `net`。 |
| `OCUDU_DEPTH3_DOMAIN_GATE` | `none` | `none`/`off`/`0` 关闭；名称以 `n` 开头（当前 `net`）= 按臂自身测量门控；其他值 = 用经典 estimator SNR。策略门默认关闭。 |
| `OCUDU_DEPTH3_MIN_PRB` | `1` | 最小授权宽度；`0` 也按 1 处理。大于 1 才会恢复旧的分配下限策略。 |
| `OCUDU_DEPTH3_BUCKETS` | `AUTO`（用 bundle 自带的 `buckets/`） | `none`/`full`/`0` 关闭窄带 bucketing；也可给逗号分隔的宽度列表。选桶用宽度足够的最窄已加载桶；没有足够大的桶时该 reception 回退满带主图。 |
| `OCUDU_DEPTH3_FAST_MODEL` | 不设置（OFF） | 可选 Fast/Deep 早退图；不设置时使用主图。 |
| `OCUDU_DEPTH3_FAST_LLR_THRESHOLD` | `6.0` | 早退门限（当前用于 256QAM 的 Fast→Deep 选择）。 |
| `OCUDU_DEPTH3_NARROW_MODEL` | 不设置（OFF） | 可选的窄带专家图；不设置时用宽/主图。 |
| `OCUDU_DEPTH3_NARROW_MAX_PRB` | `8` | 使用窄带专家的最大 PRB 宽度。 |
| `OCUDU_DEPTH3_PREPARE_ON_SYMBOL` | OFF | 打开后，接收机在 DM-RS 最后一个符号到达时就得到 early measurement；当前是 A/B/时延实验开关。 |
| `OCUDU_DEPTH3_PREPARE_FULL_PLANE` | OFF | early measurement 组装 whole plane 而不是只组装 DM-RS 的 A/B 开关。 |
| `OCUDU_DEPTH3_IGNORE_REPORTING_HEADS` | OFF | 非 0 时即使模型带 reporting heads 也从 shared measurement layer 发布。 |
| `OCUDU_DEPTH3_SHARED_ENGINE` | ON | 默认共享 upper PHY 的 regular/UCI depth-3 engine stock：主模型与 bucket engine 只加载一次（当前 WP2 后 2 arm、8 个 model engine）；`=0`/false/off/no 回退 per-arm（16 个）。WP1 以结构性收益且未观察到负收益设为默认 ON；多个 arm 共享 engine 时由 engine 调用锁串行化。 |
| `OCUDU_DEPTH3_SHARED_SINR_CAL` | `AUTO`（当前代码内置的 per-Qm 标定） | 可用 `qm:slope,offset;qm:slope,offset` 覆盖；不设置不再等于恒等标定。 |
| `OCUDU_DEPTH3_GATE_REPORT` | OFF | 打开后每个 gate 样本都打印 `[depth3-gate]` 细节（调试口，不是交付默认）。 |
| `OCUDU_DEPTH3_SINR` | OFF | 不设置时不打印 SINR 百分位；打开后恢复每 1000 个 reception 的百分位行。 |
| `OCUDU_DEPTH3_TIMING` | OFF | 不设置时不打印 timing line；打开后恢复 timing report。 |

> `OCUDU_DEPTH3_DEFAULT_MODEL` 不是环境变量，是 CMake cache 变量，见 §6。
> 旧的 `OCUDU_DEPTH3_FALLBACK` 在 2026-11-02 的“默认回退开、域外降级到经典链”的测量表述以及新旧口径并存表已被当前默认取代；
> 引用旧数字时不要把非 PURE 的经典判决算成 AI 判决。当前验收引用应为最终 CRC-KO。

### 4.4 当前模型与几何

- 当前构建默认：`OCUDU_DEPTH3_DEFAULT_MODEL` →
  `lib/phy/upper/ai_signal_processors/depth3/ai_assets/depth3_ceb36_e120d_1128/CeB36_e120d.mlmodelc`。
  该 bundle 声明 `depth3_nsc=612`、Qm={2,4,6,8}、两个输出头（`llr`、`post_eq_noise`）、8 个图
  （满带 612 + 七个窄带 bucket：108/180/252/324/396/468/540）。它自 2026-11-29 起是默认模型。
- 上一个默认 `depth3_e4_real_1023/d3_e4.mlmodelc` 仍在树内，是 `--pusch_receiver_model` 一键可选的 rollback；
  旧文档里把它写成当前默认已经过时。
- 模型/几何不再按旧的 `depth3_modcond_ft` 路径描述；当前资产目录为 `ai_assets/`，当前目标小区是 N78 / 20 MHz /
  30 kHz / 51 PRB。该默认 bundle 的契约声明为 612 子载波、14 符号输入平面。N1/5 MHz 的 25 PRB 是 300 子载波，
  小于这个固定窗口；当前输入平面组装会以 `unsupported_bandwidth` 拒绝，而不是“绑定时不匹配”后静默继续。需要 N1 时
  必须换成匹配的 300 子载波模型/平面导出。
- 默认模型带 SE，窄带 bucket 是满带函数的近似而非逐位重排；不要把它写成“精确重排”。旧模型 `E4` 是回退，不是当前默认。
- 当前默认模型声明 SNR 训练范围 1.28–34.77 dB；只有显式打开 `OCUDU_DEPTH3_DOMAIN_GATE` 时才启用由它决定的
  训练域策略门。默认 gate 关闭，因此不按该范围拒收。

### 4.5 当前飞行 / 采集脚本

- 深度-3 / LLR 采集当前使用 `llr_ai_detection/wip/run_collect_leg.sh`，不是旧文档里的
  `llr_ai_detection/wip/run_leg.sh`。前者默认 `LEG_CONFIG=configs/gnb_rf_b200_tdd_n78_20mhz_llr_collect_p0default.yml`；
  `phy_pipeline_gpu/wip/run_leg.sh` 仍是通用（fused-lane）运行器，默认配置是 N1/5 MHz，二者不要混用。
- `LEG_CONFIG`、`LEG_LOGDIR`、`LEG_ALLOW_DIRTY` 仍由脚本读取（它们不是 `getenv("OCUDU_*")`，故不在 §3 自动表）。
  当前脚本还读 `LEG_NAME`、`LEG_SKIP_BUILD`、`LEG_BUILD_JOBS`；`LEG_LOGDIR`、`OCUDU_UL_DUMP` 和
  `OCUDU_HELENA_DUMP_DIR` 默认落在本次 leg 的 corpus 路径下。旧文档要求“`LEG_CONFIG` 必给”的说法只对旧运行环境成立，
  当前脚本有 N78 采集默认值；做效用测量时仍应显式给出投递形态配置。
- `LEG_ALLOW_DIRTY` 仍默认拒绝未提交源码；`LEG_SKIP_BUILD`/`LEG_BUILD_JOBS` 控制 pre-flight build。

---

## 5. 深度-4 AI LDPC 解码（当前代码，默认关闭）

- 默认 `OCUDU_DEPTH4_MODEL` 未设置 ⇒ 每个 codeblock 仍走经典 LDPC；显式设置 `.mlmodelc` 才会在 eligible CB 上
  尝试模型。深度-4 目前只覆盖一个几何（BG1、Z=96），不 eligible 或模型失败时回退经典解码。
- 深度-4 需要同一个 Apple Silicon Core ML 栈，CMake 条件为 `ENABLE_DEPTH3_AI AND ENABLE_METAL_CHEST`。

| 变量 | 当前默认 | 说明 |
|---|---|---|
| `OCUDU_DEPTH4_MODEL` | 不设置（OFF） | 可选模型路径；不设置时全部 classical。 |
| `OCUDU_DEPTH4_STARTUP_GRACE_S` | `30` | 从进程首次调用 eligibility 检查起的宽限期；宽限期内不调用模型，记录 `startup_grace`。设为 0 可关闭。 |
| `OCUDU_DEPTH4_COMPUTE_UNITS` | `all` | Core ML 的 compute-units 请求，允许 `all`/`cpu_gpu`/`cpu_ne`/`cpu`；不设置时 engine 用 `all`。 |
| `OCUDU_DEPTH4_SAMPLE` | `1` | 每 N 个 **eligible** codeblock 才给模型一次；默认 1 = 每个都试。用于覆盖率测量，不代表模型能跟上实时。 |
| `OCUDU_DEPTH4_DEBUG` | OFF（设置即开） | 打印 eligibility、模型调用和 fallback 决策；会加日志，不建议常开。 |
| `OCUDU_DEPTH4_DUMP_DIR` | 当前实现无环境时落 `/tmp/depth4_dump` | 当前代码在 interesting call（退化或模型 CRC 失败）会 dump，环境只覆盖目录；源码注释仍写“Enabled only by DUMP_DIR”，这是过时注释，实际行为以代码为准。 |

> 深度-4 是研究/回放阶段的 opt-in 路径；它不是 depth-3 的替代，也不是当前默认 LDPC。与深度-4 对应的参考 LLR 采集见
> `OCUDU_LDPC_DUMP*`（§6）。

---

## 6. CMake、采集、回放与当前诊断

### 6.1 构建选项

| 选项 | 默认 | 说明 |
|---|---|---|
| `ENABLE_DEPTH3_AI` | Apple Silicon 上 ON，其他平台 OFF | 编译 depth-3 Core ML arm 的 Core ML/输入平面 core；非 Apple 打开会 fatal。 |
| `OCUDU_DEPTH3_DEFAULT_MODEL` | 当前 `.../depth3_ceb36_e120d_1128/CeB36_e120d.mlmodelc` | **CACHE FILEPATH**；改文件里的 `set()` 不生效，需 `cmake -U OCUDU_DEPTH3_DEFAULT_MODEL` 或重新配置/构建。`--pusch_receiver_model` 可覆盖。 |
| `ENABLE_METAL_LDPC` / `_CHEST` / `_DFT` / `_EQUALIZER` / `_DEMODULATION` | Apple Silicon 上 ON，其他平台 OFF | 分别编入 Metal 模块；对应 `OCUDU_METAL_*_AVAILABLE`。 |
| `ENABLE_METAL_STATS` | OFF | `[metal_stats]` 的编译门。 |
| `ENABLE_CE_TIME` | OFF | CE phase timing 的编译门（`[mmse_time]` / `[helena_time]`）。 |
| `ENABLE_FLOW_PROBES` | OFF | 许多 `OCUDU_UL_*` / `OCUDU_SCHED_*` 探针的编译门；运行时再开环境变量。 |
| `ENABLE_UL_CAPTURE` | OFF | `OCUDU_UL_DUMP*` 采集代码的编译门；未编入时这些环境变量不产生捕获。 |

### 6.2 采集 / 回放环境变量

| 变量 | 当前默认 | 说明 |
|---|---|---|
| `OCUDU_LA_LOG_EVERY` | `100` | 调度器 `LA UL MCS (effective)` 的采样间隔；采集通常设 1。当前 `run_collect_leg.sh` 默认设 1。 |
| `OCUDU_UL_DUMP` | 不设置（OFF） | **前缀，不是目录**：写出 `<prefix>_<sfn>_<count>_<rnti>.*`；目录必须先存在。当前 collector 默认落到 leg 的 `cap/` 下。 |
| `OCUDU_UL_DUMP_COUNT` | `8`（代码默认）；collector 脚本常设 `100000` | 通过过滤器的 reception 预算；耗尽后本 leg 不再写。 |
| `OCUDU_UL_DUMP_LLR` | OFF | 同时写 `_llr.bin`；当前 collector 默认关闭（曾经打开过，之后为避免大占用关掉）。 |
| `OCUDU_UL_DUMP_RV` | `ALL`（不设置） | 只看某一个冗余版本时设置；做单次 reception 解码判据通常设 0。 |
| `OCUDU_UL_DUMP_MIN_RB` / `OCUDU_UL_DUMP_MAX_RB` | `0` / `0` | 分配宽度过滤；0 表示不限。被拒 reception 不消耗预算。 |
| `OCUDU_UL_DUMP_TD` | 不设置（OFF） | 在 DFT 前写时域样本，可与资源网格捕获配对；这是唯一能重放前端的捕获。 |
| `OCUDU_UL_DUMP_TD_SLOTS` | `4` | 时域捕获的 slot 上限。 |
| `OCUDU_UL_CAPTURE_VERBOSE` | OFF | 打开采集 heartbeat；不设置时 keepalive 行被压住。 |
| `OCUDU_CORPUS_BINARY_STAMP` | 不设置 | 写进捕获语料 `record.jsonl` 侧车的 binary 标识；只接受安全字符，用于证明捕获来自哪个二进制。 |
| `OCUDU_HELENA_DUMP_DIR` | 由 collector 派生到 leg 的 `tb_live/` | Helena 估计器/decoder 的 dump 目录；collector 会拒绝继承上一条 leg 的目录。 |
| `OCUDU_HELENA_DMRS_DUMP` | OFF | DM-RS 处理的 dump 目录；当前设置即开。 |
| `OCUDU_LDPC_DUMP` | OFF | LDPC 输入/软输出 dump 目录；未设置时只有每 decode 一个分支的代价。 |
| `OCUDU_LDPC_DUMP_ITERS` | OFF | 是否写每次迭代的软比特。 |
| `OCUDU_LDPC_DUMP_COUNT` | `0`（无上限） | 最大 block 数；0 表示不封顶。 |
| `OCUDU_LDPC_MAX_ITERATIONS` | `0`（不封顶） | 仅作为 instrumentation cap，把 decoder 的 `max_iterations` 压低；不是 decoder 配置。 |
| `OCUDU_REPLAY_RECEIVER` | 不设置 | `classic` / `ai`；回放的 receiver backend。 |
| `OCUDU_REPLAY_MODEL` | 不设置 | 深度-3 `.mlmodelc` 路径。 |
| `OCUDU_REPLAY_REPORTING` | 不设置 | `classic` / `net`；不设置时保留应用默认 `classic`。 |
| `OCUDU_REPLAY_CSV` | 不设置 | 每次 reception 追加一行 CSV；shell 循环跑多个捕获时追加到同一文件。 |
| `OCUDU_REPLAY_DEC_ITERATIONS` | `6` | replay 的 LDPC 最大迭代数。 |
| `OCUDU_REPLAY_PREPARE` | OFF | 在 `process()` 前调用 `prepare()`，用于 early-measurement 回放。 |
| `OCUDU_REPLAY_TRACE` | OFF | 打印 replay 步骤和 notifier 事件。 |

### 6.3 其它当前诊断旋钮

以下旋钮都在自动表 §3 中，但不在两条旧验收闸门的固定白名单里；如果需要带进验收腿，必须显式改
`leg_gate.sh` / `milestone_audit.sh`，并先有一条已知好腿。

- `OCUDU_RECEIVER_PROBE`：PUSCH receiver seam 探针，默认关闭。
- `OCUDU_UL_PHASE_INTERIOR`：eqdem 段内部的 A/B 拆分报告，默认关闭。
- `OCUDU_CE_REFINER_VERBOSE`：每 hop 的 CE refiner 日志，默认关闭。
- `OCUDU_DEPTH3_GATE_REPORT` / `OCUDU_DEPTH3_SINR` / `OCUDU_DEPTH3_TIMING`：depth-3 调试打印，默认关闭（见 §4.3）。
- `OCUDU_DEPTH4_DEBUG`：depth-4 eligibility / 模型调用调试，默认关闭（见 §5）。
- 其它新加入的 `OCUDU_CE_*` / `OCUDU_EQ_*` 缺省 ON 旋钮见 §1；它们通常不写进 `knob :` 登记行，不设置就是交付形态。

### 6.4 本版补录：此前漏掉的 helper 读取旋钮

旧生成器只匹配字面量 `getenv("OCUDU_*")`，因此漏掉了把变量名作为参数传给 helper 的 25 个旋钮名。本版把这些
读取点也加入自动表（`HELPER_RX`：`env_us` / `env_unsigned` / `stage_repeat` / `compute_units_from_env`）。
它们主要分四组：

- `OCUDU_CE_COMPUTE_UNITS`（默认 `all`）：AI CE / Helena 路径的 Core ML compute-units 请求；与
  `OCUDU_DEPTH3_COMPUTE_UNITS`、`OCUDU_DEPTH4_COMPUTE_UNITS` 是三个独立开销。
- `OCUDU_CE_*_REPEAT`（10 个：`CORR`/`INV`/`W`/`REFORMAT`/`LSE`/`CFO`/`SMOOTH`/`SIGMA2`/`POWER`/`EPRE`，默认 1）：
  CE 每个阶段重复 dispatch 的测量旋钮；重复不会改变输出，重复次数被夹在 1–64。
- `OCUDU_UL_PACED_THREADS`（默认 1）与 `OCUDU_UL_PACED_COMMIT_{LEAD_US,WAIT_US,THREADS}`
  （默认 0 / period 的一半 / 1）：paced-lane / paced-commit 实验臂的线程数与节拍修饰符，只在对应臂开启时有意义。
- `OCUDU_UL_LANE_GRID_LEAD_US`（默认 200）：lane grid 的 lead 参数；`OCUDU_HANDOFF_*` 与
  `OCUDU_PROBE_SYMBOLS`/`K`/`ITERS`/`LAYERS`/`PORTS` 则是 Metal 离线测试 harness 的尺寸/迭代参数（首个读取点在
  `test/`，本来就不上空口）。`OCUDU_PROBE_RE` 原本已由直接读取进入表中，本版只是补上了另一处 helper 读取点。

这些变量的默认值已按其 helper 的 fallback 写进 §3；它们中没有任何一个被自动加入验收腿白名单。

---

## 7. 已移除 / 不再读取的旋钮

以下变量在旧版本曾被 `getenv` 读取，但当前代码树已经没有任何读取点；不应再把它们写进新的运行配置或验收白名单。
旧文档的相应描述已从自动表和旧版人工附录删除：

| 变量 | 状态 |
|---|---|
| `OCUDU_UL_RX_POOL_DROP` | 已移除；当前 lower PHY 不读取 |
| `OCUDU_UL_RX_POOL_DROP_FORCE` | 已移除 |
| `OCUDU_UL_RX_POOL_SIZE` | 已移除 |
| `OCUDU_UL_RX_SYMBOLS` | 已移除；旧文档的 `=1` 默认说明不再适用 |

> `OCUDU_DEPTH3_DEFAULT_MODEL` 不是移除，而是 CMake cache 变量；见 §6.1。

旧人工附录中的以下说法也已失效：

- “`OCUDU_DEPTH3_FALLBACK` 不设 = 默认回退开，所以验收要手动设 `none`”：对当前 `npu` 默认，translator 已把未设置值设为
  `none`；显式环境仍优先。只有不经过 `npu` 翻译/直接构造 arm 时，源码级 fallback 默认仍为开。
- “`OCUDU_DEPTH3_DOMAIN_GATE` 默认 `net` / pure 强制 `net`”：当前默认是 `none`；pure 只把显式 `estimator` 改成
  `net`，不会把 `none` 改成门控。
- “`OCUDU_DEPTH3_COMPUTE_UNITS` 默认 `all`”：当前默认是 `cpu_ne`；`all` 是显式 A/B 选择。
- “`OCUDU_DEPTH3_MIN_PRB` 由平面决定”：当前代码是 `1`。
- “默认模型为 E4 / 路径 `depth3_modcond_ft`”：当前默认是 `CeB36_e120d` 的 `depth3_ceb36_e120d_1128`；E4 只作 rollback。
- “`run_leg.sh` 就是深度-3 采集脚本，默认 N1 5 MHz”：当前深度-3 采集用 `run_collect_leg.sh`，默认 N78 采集配置；
  `run_leg.sh` 仍是通用 fused-lane 运行器，默认 N1。

---

## 8. 生成说明、腿日志与白名单约束

- 这个清单的自动部分从当前 HEAD 的直接 `getenv("OCUDU_*")` 和 helper 传名的读取生成；人工部分（§4–§8）在生成器之外维护。重新生成时仍使用：
  `python3 doc_chinese/phy_latency/wip/gen_knob_inventory.py > doc_chinese/ocudu_env_knobs_inventory_and_leg_whitelist.md`，随后把本人工节重新接到自动输出后面。本版自动表共 **215** 个旋钮（含前版补录的 25 个此前漏掉的 helper 读取旋钮）。
- 与上一版自动表相比：**214 → 215** 个旋钮（新增 `OCUDU_UL_RX_HALF_SLOT`，默认 OFF；上一版新增 `OCUDU_DEPTH3_SHARED_ENGINE`；前一轮 143 → 213 的变化与 25 个 helper 读取旋钮见此前记录）；本版新增 `OCUDU_UL_RX_HALF_SLOT` 为 P3-A 诊断，默认 OFF，不改变交付默认 ON 集合；上一版 `OCUDU_DEPTH3_SHARED_ENGINE` 已从 OFF 改为默认 ON（WP1 最终交付），交付默认 ON 集合相应 +1。旧的腿计数在本次生成时不可恢复（见上），因此不拿来与新版比较。
- 本次生成时 `doc_chinese/*/wip/logs` 中没有任何 `*.log.stderr`，所以“飞过的腿”整列为 0、§3.1 的“没有腿登记行”不能
  用来判定退役。历史腿计数在旧提交中；恢复日志后重跑生成器可恢复该列。源码中已移除的旋钮在 §7 单列，自动表不显示它们。
- 两条旧验收闸门（`milestone_audit.sh` 的 `kNOB_ANY`/`kNOB_EQ`、`leg_gate.sh` 的 `KNOB_ANY`/`KNOB_EQ`）仍然是 §2 中
  列出的固定集合；本次没有扩大这两个白名单。新诊断（`OCUDU_RECEIVER_PROBE`、`OCUDU_UL_PHASE_INTERIOR`、`OCUDU_UL_RX_HALF_SLOT`、
  `OCUDU_CE_REFINER_VERBOSE`、深度-3/深度-4 打印开关等）仍需要一条已知好腿和显式闸门修改才能进入验收白名单。
- 当前状态以本文件 §1–§3 的自动表 + §4–§7 的人工更新为准；旧版按日期命名的“增补”章节和旧的 fallback/域门测量表已被本节取代。

---

*人工判读更新：2027-01-01（当前分支 `apple-silicon`；代码核对依据当前工作树）。*
