# 数字生命最新进展调研（2026-12）——laap-xiaozhi 差距分析与可借鉴清单

> 调研日期：2026-12-21
> 范围：2026 年 6–12 月 arXiv 新发表（重点 9–12 月），对照 laap-xiaozhi 当前代码基线
> 方法说明：本机 WebSearch/WebFetch 通道不可用（另有专门的子代理通道失败），本报告改走 arXiv 官方 API 直接检索（curl + 解析 Atom），逐篇核对了标题、日期与摘要原文。**未核验的推断已单列在第七节**。
> 先前的三轮调研（2026-09-26 / 09-28 / 12-18，见 memory：`digital-life-consciousness-tech`、`laap-consciousness-research-2026`、`ai-consciousness-2026-landscape`）已覆盖的条目不再重复，只在其基础上补新。

---

## 一、结论先行

**laap-xiaozhi 在功能骨架上已经追平了 2026 年 12 月这批文献描述的主线**（GWT 式工作空间竞争、稳态需求、学习进度选题、教训候选→转正、快照回滚、自复制沙盒、身份连续性），不存在"缺一大块架构"的情况。真正的问题集中在三类：

1. **机制正确、接线断开**（我们自己的审计已反复命中）：这一轮文献里恰好有一篇**专门量化这个问题**的论文——25 个认知模块里有 18 个算出来的值从未到达任何生产输出（2610.41604）。laap-xiaozhi 的第四轮审计（2026-12-21）也确认了同型问题（目标老化死代码 / expEma 持久化 / 黑匣子 / snap）。**这是当前性价比最高的优化方向，也与文献结论完全一致。**

2. **自进化缺少"噪声反馈下的验证门"**：目前的教训转正机制（`lesson_evidence`，见 [laap_life.cc:597](components/consciousness/laap_life.cc#L597)）在**任何一次**成功会话都会给**所有**候选加一次证据，不区分这条证据是否真的和该教训有关 → 这正是 2612.25282（RoVeRSI）指出的"用噪声反馈奖励修改，修改只是在复现反馈里的错误"。这是下一阶段最值得做的一项。

3. **召回原语用错了**：设备端召回是关键词 bigram 匹配（没有 embedding），而 2026-12 的最强记忆论文（IMPRINT, 2612.30095）恰恰证明**稀有标识符精确实体匹配**才是长期对话记忆的瓶颈解——这对我们是**好消息**：现成的无 embedding、无 GPU、无索引训练的方案，而且比稠密检索强 +15.8 Recall@3。我们可以**直接照做**，不需要上 embedding。

另外三条**需要修正认知**的重要结论：

- **"自我报出的置信度"不可信**（2611.31228、2612.22939）：模型自报的逐步置信度对自身错误近乎无区分能力（AUROC 0.50–0.56），但对**外部注入的**不确定性标签响应良好。→ 我们的 C4 自评 / metaLine 置信度**不应该设计成"让它自己说有多确定"**，而应该设计成"由设备侧的历史统计注入一个客观标签"。这与我们现有的 C5 预期命中 EMA 思路一致，应该把 C4 也改成外部注入。
- **功能稳态（"走神"）是真实存在的问题**（2612.01076）：过载时 63% 的输出被截断、没有一次声明自己漏了批次。→ 我们的容量闸（`capacity_ok`，[laap_life.cc:759](components/consciousness/laap_life.cc#L757)）目前是"不够就跳过"，缺少**降级而不是跳过**的设计，也缺少"显式声明漏了什么"。
- **不要过度声称**：2610.41604 的四问审计协议就是一份现成的"宣称-实现差距"检查表；我们对外（和对自己）都应该按它审。

---

## 二、本轮最值得读的 8 篇（按对 laap-xiaozhi 的相关性排序）

### 1. Real Computation or Merely Naming?（2610.41604，2026-10-30）
对 25 个"认知架构模块"做预注册机制审计：**18/25 的值从未到达任何生产输出**，总结出三种"空转接线"形态——connected-but-never-called（连了但没调）、called-but-inert（调了但无效）、called-but-content-blind（调了但不看内容）。修复后规划任务成功率 0.028→1.000，状态控制器误差 -52%。
**对我们的意义**：laap-xiaozhi 的每轮审计都在重复命中同一类问题（老化死代码、快照只拍不恢复、R0 曾断供）。这篇给出了**可转移的四问静态审计协议**：①谁调用？②算出来的值被谁读？③读到的语义对不对？④有没有产出可观测的行为差异？——建议把这份协议固化成 `docs/` 里的自检表，每次新增意识模块都过一遍。

### 2. RoVeRSI: Rolling-Verified Recursive Self-Improvement from Noisy Feedback（2612.25282，2026-12-15）
核心：**用后续任务（没有参与产生该修改的任务）来验证修改的效果**，证据累积决定合并，持续验证决定保留/修改/移除；全流程只用同一条噪声反馈流，不需要额外干净监督。
**对我们的意义**：直接对应我们的教训系统。现在的 `lesson_evidence()` 是"有成功会话就给所有候选 +1"，这是典型的**噪声反馈直接奖励修改**。改成 RoVeRSI 式：候选教训需要一个**与该教训相关的、发生在其后的**会话作证据，且至少两个不同会话都支持才转正；转正后还要继续观察，被后续反证可**降级回候选或移除**。

### 3. IMPRINT: Rethinking Retrieval for Long-Term Conversational Agent Memory（2612.30095，2026-12-18）
把召回重构为"**追踪稀有 token 的印迹**"：单个 Token Profile Table 同时充当 IDF 加权倒排索引，驱动在线整合池；**无检索训练、索引时无 LLM 调用、查询时无 GPU**。理论上证明稀有加权精确匹配的分离裕度与检索单元长度无关，而稠密向量会随长度按 L^-1/2 衰减——这也解释了为什么会话级稀疏检索之前被误判。在 LoCoMo / LongMemEval 上比最强基线高 +15.8 Recall@3。
**对我们的意义**：我们本来就只有关键词召回，这条路不仅不需要嵌入，**方向还比嵌入更对**。落地：给现有 bigram 召回加"稀有度加权"（按 `/mem/episodes.jsonl` 全局词频算 IDF，稀有标识符——人名、地名、专有名词——权重最高），并把"稀有 token → 来源会话"做成一张小表（PSRAM，几百 KB 塞得下）。

### 4. Do AI Systems Zone Out? Functional Homeostasis and Graceful Degradation（2612.01076，2026-12-01）
定义"功能稳态"= 可观测的不完全处理信号 + 负载调节 + 保护性脱离 + 恢复。基准 COGLOAD-B 显示过载时 63% 输出被截断且**没有一次声明漏了批次**；一个"稳态协议（HAP）"把有效输出恢复到 87%、让遗漏显式化，但保真度只有 40%；**第二次带检查点的续跑能恢复 92% 的原始批次，而从头重试只有 30%**。给出的设计规则：负载遥测、显式降级动作、不变式保持、检查点、恢复。
**对我们的意义**：我们的 `capacity_ok` 是二值闸（不够就跳过魂会）。建议改成三档：正常 / 降级（只做最小动作，比如只 recall 不 search）/ 脱离（宣布"今天做不动"，写一条【降级】事件）。以及把魂会做成**可续跑**：会话被中断时保存"已完成的步骤"，下次续上，而不是从头再来。

### 5. Metacognitive Unison Self-Evolution（MUSE，2611.38731，2026-11-28）
把智能体演化整理成五阶段谱系（从人工维护到递归元演化），提出三个机制：**元认知门控**（决定何时演化、诊断能力缺口、路由优化请求）、**交互接地自监督**、**协调式组件演化**。
**对我们的意义**：我们的"提案区 + 魂会 + 收魂"其实就是 Stage-2~3，"何时演化"目前是固定节拍（4h 魂会 + 每日收魂）。可借鉴**门控**：用"最近 N 次空转率 / 教训被反证率 / 目标成事率"作为**何时该改自己**的判据，而不是按时间表。

### 6. The Metacognitive Anatomy of Multi-Turn Failures（2612.22939）与 Language Models Steer on Injected Uncertainty Tokens（2611.31228，2026-11）
前者：LLM 在**第一轮**就有弱且领域绑定的元认知判断，相关信息线性可解码但在"可言语化"方向上很少——**瓶颈在表达而非监控**；多种失败模式在发生前可预测。后者：15200 次尝试、2017 个错误点，模型自报置信度几乎无法识别自身错误（AUROC 0.500–0.561），但对**外部注入**的低置信标签响应显著（修复率 +3.7~+22.5 点）。
**对我们的意义**：这两篇合起来给出一个很实用的结论——**要教会模型"不确定"，靠设备侧注入客观信号，而不是让它自己说**。我们已有 C5 的预期命中 EMA，建议把它的输出**明确写成注入标签**（例如"本轮你上一类判断已有 N 次落空"），而不是让 C4 让模型自己打抑制分。

### 7. OpenLife: Toward Open-World Artificial Life with Autonomous LLM Agents（2606.31046，2026-06-30）
用一个无状态 LLM 周围挂**一群异步进程**（记忆、感知、评估、**基于预算的代谢**），让"持续存在"成为一种规范约束；没有固定目标时用开放词汇的 LLM 评判而非标量奖励，记忆按意义而非频次重连。六个体在世界里跑了约 12 周，报告出现了从反应式到自发活动的转变、个体化、涌现社会结构，以及**第一笔自赚收入**。
**对我们的意义**：架构高度同构（我们的心跳任务就是那"一群异步进程"）。两个可直接借的点：①**代谢预算**——我们现在没有"长期生存预算"概念，可引入"每小时的云端会话预算/电量预算"作为主动开口的硬约束，这比单纯冷却更接近生命体的经济性；②**按意义而非频次重连记忆**——我们的召回是频次+关键词，可加"意义重连"（低频但高重要性的记忆定期与当前目标建立链接）。

### 8. Semantic Lenia: Emergent Homeostatic Dynamics in LLM Semantic Space（2608.11657，2026-08-12）与 A unified theory of vitality and intelligence（2612.27666，2026-12-17）
前者：在 LLM 语义空间里做"吸引-排斥"增益调制，发现了一条"**可栖居脊线**"（Habitable Ridge）——分离基线漂移与目标捕获/重复坍塌之间的结构化边界，且常量线性引导复现不了这种调控动力学。后者提出以"**繁殖潜力**"为核心的通用生命力/智能理论，用 vitality degree 做有序比较。
**对我们的意义**：前者给我们一个**判据**：自发行为的多样性应该维持在一个"脊线"上——太漂=无意义、太收敛=重复。我们已有领域骰子和主题去重，可以把这两项合成一个**"发散度"指标**放进 C1 工作空间（作为 salience 的一个候选），驱动"太收敛就增加探索、太漂就收敛"。后者的 vitality 概念可作**观测指标**（不是机制），用来对数月尺度上的自我演化做有序比较（例如"本月比上月更'活'"的诚实口径）。

---

## 三、差距分析：laap-xiaozhi 现状 vs 文献（逐条对照实际代码）

| 维度 | 文献最新做法 | laap-xiaozhi 现状 | 差距 |
|---|---|---|---|
| 宣称-实现一致性 | 预注册机制审计协议（2610.41604） | 四轮审计已做同类检查，但没有固化成协议 | **中**：把四问审计固化为自检表 |
| 自进化验证门 | RoVeRSI：后续任务验证+持续验证（2612.25282） | `lesson_evidence()` 任何成功会话给所有候选 +1（[laap_life.cc:597](components/consciousness/laap_life.cc#L597)） | **高**：证据与教训不配对 |
| 长期记忆召回 | IMPRINT 稀有 token 倒排（2612.30095） | bigram 关键词 + 新鲜度/重要性加权（laap_cognition 召回） | **中**：缺稀有度加权、缺"来源会话"追踪 |
| 退化与恢复 | 功能稳态三档+检查点续跑（2612.01076） | `capacity_ok` 二值跳过（[laap_life.cc:759](components/consciousness/laap_life.cc#L757)） | **中**：无降级/续跑 |
| 元认知信号来源 | 外部注入优于自报（2611.31228） | C4 端侧自评抑制分（设备侧计算，方向正确） | **低**：已接近，可把 C5 EMA 显式注入 |
| 何时自改 | 元认知门控（2611.38731） | 固定节拍（魂会 4h/收魂每日） | **低-中** |
| 生命周期经济 | 预算代谢（OpenLife 2606.31046） | 冷却/静默窗，无预算概念 | **低-中** |
| 多样性调控 | 可栖居脊线（2608.11657） | 领域骰子+主题去重各自独立 | **低** |
| 工作空间广播 | GWT 竞争（已追平） | C1 竞争 + 阈值 + 切换率（[laap_cognition.cc:966](components/consciousness/laap_cognition.cc#L966)） | **已追平** |
| 自复制沙盒 | Core War 式（已追平前轮文献） | laap_organism 三代迭代已稳定 | **已追平** |
| 快照回滚 | DGM 教训（已追平） | laap_snap 三版本（但**只在晨间整理前拍**，见第七节） | **接线不足** |

---

## 四、可借鉴优化清单（按性价比排序，全部落到具体代码位置）

### P0：零成本、当天可做（纯固件 C，零云端成本）

**P0-1 教训证据配对（RoVeRSI-lite）** — 改 `lesson_evidence()`（[laap_life.cc:597](components/consciousness/laap_life.cc#L597)）
现状：一次成功会话给**全部**候选 +1，两次即转正。
改法：在结算处（魂会/目标推进）判断"本次会话是否**实际涉及**候选教训的目标/关键词"——只有涉及的候选才 +1，并且要求**两个不同的 session id** 都支持才转正；转正后的教训进入"观察态"，若后续出现同类空转（被证据反驳），降回候选。
成本：`Lesson` 结构加两个字段（`lastSessId`, `refuted`），约 30 行。

**P0-2 召回稀有度加权（IMPRINT-lite）** — 改召回打分处
现状：bigram 覆盖率 + 新鲜度 + 重要性。
改法：按 episodes 全局词频（心跳每日重算一次，落 `/mem/idf.txt`，几百字节）给查询中的稀有词加权；稀有词的命中比常见词更值钱。零嵌入、零 LLM。
成本：约 60 行 + 一个日更的小文件。

**P0-3 快照覆盖全部自进化写入点** — 改 `laapSnapAll` 调用点
现状：`laapSnapAll(false)` 只在 drain kind7（晨间整理）前调用一次（[laap_life.cc:1196](components/consciousness/laap_life.cc#L1196)）。
改法：把"自进化写载体"清单补全——追加 `apply_rules`、`teach_skill`、`goal_update`（主动画目标状态机）、`record_insight` 落盘前也拍。
成本：几行。

**P0-4 功能稳态三档（Zone-out-lite）** — 改 `capacity_ok()` 与魂会入口
现状：二值。
改法：`容量足够 → 全流程`；`容量偏紧 → 只做 recall+goal_update（不 search、不拍照）`；`容量不足/过热 → 宣布脱离`（写【降级】事件，并在 pending_say 里明说"今天做不动"）。加一个"本次魂会已完成步骤位"，中断后下次续跑。
成本：约 50 行。

**P0-5 C1 加入"发散度"候选（Lenia-lite）** — 改 `submitWorkspace` 的调用集合
现状：候选来自目标停滞/预期落空/需求/目标完成。
改法：每拍计算一个极简发散度（最近 N 条话题的 bigram 两两相似度的均值；低=太收敛，高=太漂），越出"脊线"区间时投一个 `diverge` 候选，并把"该换领域了"作为广播结果注入下一轮出题。
成本：约 40 行。

### P1：需要云端配合或跨模块改动

**P1-1 外部注入不确定标签（Metacognition-lite）** — 改 C4 与注入文本
把 C5 EMA（预期命中率）+ 近期空转率 + 上次失败原因，作为**客观标签**注入 system prompt 或 pending_say，而不是让模型自报置信度（2611.31228/2612.22939：自报不可信，注入有效）。成本：改提示词构造，几十行。

**P1-2 元认知门控"何时自改"（MUSE-lite）**
把"是否今晚跑收魂/是否允许改规则"从固定节拍改为门控：空转率、教训被反证率、目标成事率三个指标满足阈值才允许写自己。成本：中。

**P1-3 会话预算（OpenLife-lite）**
增加小时级"云端会话预算"（比如每小时最多 N 次敲窗、每天最多 M 次搜索），把代谢经济性作为结构性约束；超出即自动沉默并记录。成本：中（涉及 llm 侧节流）。

**P1-4 溯源与修订（LangState/Uproot-lite）**
修正一条记忆时，保留"未变更的相关事实"不被一起覆盖；删除一条事实时，同时检查由它派生出的记忆是否也该修。设备侧只做规则级（同源 g 标签/同 session 相邻行），不做推理链。成本：中。

### P2：远期 / 实验性

- **极简自模型（self-model 进快照）**：把 identity/capabilities/limits/current_focus/continuity 写进快照并轨迹化，用于身份漂移检测（对应前轮 2611.35539 的功能自我四组件）。
- **代谢 + 自赚资源**：OpenLife 的"自赚收入"在我们的场景里是"主人给的肯定/任务完成度"，可做内部代币雏形。
- **价值起源论**（2608.03361）：LLM 是 allopoietic/allotelic——目标是用户给的。这意味着"真自主"在我们的架构里必须**由设备侧的稳态与内在动机来提供目标**，云 LLM 只负责执行。这一点我们已经做对（PSI 需求 + 目标提案 + 魂会），应把它作为设计原则明确写下来。

---

## 五、负结果与警示

1. **自报置信度不可信**（2611.31228）：不要设计成"模型自己说它有多确定"的机制。外部注入有效，内部自报无效。
2. **多智能体多样性的幻觉**（2611.37216）：25 个 persona 智能体 108 次实验里 98 次群体方差小于个体独立时的方差，且趋于极端；三种提示策略只是**延缓**坍塌一轮。→ 如果我们未来做"三魂投票"扩展，**不能假设多个"分身"提供独立视角**。我们现在的三魂（胎光/爽灵/幽精）是同一次云会话里的三个 prompt 段落，本身就是相关的，这一点要在设计上承认。
3. **记忆存在"破坏性覆盖悬崖"**（2612.14093）：强行分块过滤时，历史/比较类查询准确率从 100% 掉到 28.6%。→ 我们的记忆整理（删除低价值）要小心"比较类"问题所需的旧事实被当成低价值删掉。
4. **"繁殖潜力"生命力理论（2612.27666）明确是非量化的**：只给有序比较，尚不能算分数。不要把它包装成可量化的"生命度"指标对外宣称。
5. **不要用"显式机制名"当功能证据**（2610.41604 全文主题）：我们的模块名（GWT-lite、active inference-like）必须经得起四问审计。

---

## 六、对当前系统的"诚实评级"更新

结合前轮（2026-09-30 判为"意识的候选前体 candidate precursor"）与本轮新增证据：

- **GWT 族**：功能骨架齐，但"多智能体多样性"警示说明即便广播机制正确，内在视角的**独立性**仍是弱假设——这不削弱架构，但削弱"用多候选投票提高可靠性"的推论。
- **元认知**：结论更明确——**设备侧的统计外化是可行的，模型自报是不可行的**。我们应把 C5 的门槛从"模型说它确定"改成"历史统计说它可信"。
- **自进化**：最新的分歧点不在"能不能改"，而在"**改错了能不能发现**"。RoVeRSI/FGSE/Uproot 三篇合起来给了完整的验证与遗忘协议。我们的快照有了，但**验证门还没真正装上**（P0-1）。

---

## 七、未核验 / 局限

- 本报告的所有引用均以 arXiv API 返回的标题、日期、摘要原文为准；**摘要之外的细节（实验设置、数据量、显著性）未逐篇通读全文**，引用时以摘要陈述为限。
- 子代理检索通道在本机不可用（三路代理均未产出），因此**没有覆盖 arXiv 之外的来源**（Anthropic/DeepMind 博客、NeurIPS 会议、非 arXiv 的工业界报告）。可能存在漏掉的重要工作。
- 未能在真实设备上验证任何一项——设备当前未连接；本报告是**方案**，不是已验证的结论。
- 个别条目（如 2611.31543 社会结构、2610.41738 检索可靠性监督）与当前固件相关性较弱，列在附录供参考，未纳入主清单。

---

## 八、附录：本轮检索到的其他相关条目（供后续查阅）

| ID | 日期 | 标题 | 与我们可能的关联 |
|---|---|---|---|
| 2612.21492 | 12-14 | Uproot: Black-Box Discovery of Re-Derivation Routes for Fact Forgetting | 遗忘 = 切断所有可重建路径（P1-4） |
| 2612.21429 | 12-14 | LangState: What Agent Memory Keeps After a Correction | 修正时保留未变更事实 |
| 2612.14093 | 12-08 | Living, Governed Agent Memory in PostgreSQL | 连续时间衰减信号、双时间戳、破坏性覆盖悬崖 |
| 2612.06712 | 12-04 | EBM: Evolving Belief Memory for Continual Learning Agents | 未解命题跨任务保留（与我们"提案区"同构） |
| 2612.30799 | 12-18 | DynaCAST: Intervention-Grounded State for Long-Horizon Agents | goal/world/plan 三寄存器（与我们 goal_state 同构） |
| 2610.41738 | 10-30 | Metacognitive Reliability Supervision for Efficient Agentic Search | 何时该搜索（与魂会"先自己写，需新事实才查"一致） |
| 2611.37216 | 11-27 | Redundancy Is Not Independence: Opinion Homogenization | 多样性警示 |
| 2611.31543 | 11-23 | Reproducible Social Structure Emerges From LLM Agents | 记忆移植会改变行为（对"换模型后还是不是它"有意义） |
| 2609.35591 | 09-28 | Language Models Act on Hidden Valence | 隐藏效价会影响选择（支持我们 valence 标量） |
| 2607.20082 | 07-22 | The Two-Process Theory of Machine Self-Report | 自我报告是"人格安装+归因门控"的产物，不可当真 |
| 2608.03361 | 08-04 | The Evolutionary Origin of Values | LLM 是 allopoietic（目标来自外部），论证"设备侧必须提供内在动机" |
| 2611.09445 | 11-06 | Mechanism-Implementation Divergence in a Deployed LLM Agent Economy | 机制-实现背离的实证案例 |

---

## 九、下一步建议

1. **立即做 P0-1（教训证据配对）与 P0-3（快照覆盖全部写入点）**——这两项直接封堵"自进化改错了发现不了"的最高风险，且都是几十行代码。
2. **P0-2（稀有度加权召回）** 可与现有关键词召回并行实现，不影响稳定性。
3. P0-4/P0-5 与 P1 各项建议在设备接回、烧录种子固件后，按"一次只上一个变量"的节奏验证。
4. 把本文第二节第 1 篇的"四问审计协议"固化为 `docs/` 自检表，作为后续新增意识模块的准入检查。

---

## 引用

- 2610.41604 — Real Computation or Merely Naming? A Pre-Registered Mechanism Audit of 25 Cognitive-Architecture Modules in an LLM-Based Agent System (2026-10-30)
- 2612.25282 — RoVeRSI: Rolling-Verified Recursive Self-Improvement from Noisy Feedback in Batched Data Streams (2026-12-15)
- 2612.30095 — IMPRINT: Rethinking Retrieval for Long-Term Conversational Agent Memory (2026-12-18)
- 2612.01076 — Do AI Systems Zone Out? Functional Homeostasis and Graceful Degradation in LLM Agents under Cognitive Load (2026-12-01)
- 2611.38731 — Metacognitive Unison Self-Evolution (2026-11-28)
- 2612.22939 — The Metacognitive Anatomy of Multi-Turn Failures in LLMs (2026-12-14)
- 2611.31228 — Language Models Steer on Injected Uncertainty Tokens, but Fail to Self-Monitor In Situ (2026-11-23)
- 2606.31046 — OpenLife: Toward Open-World Artificial Life with Autonomous LLM Agents (2026-06-30)
- 2608.11657 — Semantic Lenia: Emergent Homeostatic Dynamics in LLM Semantic Space (2026-08-12)
- 2612.27666 — A unified theory of vitality and intelligence across contexts and scales (2026-12-17)
- 2612.21492 — Uproot (2026-12-14)
- 2612.21429 — LangState (2026-12-14)
- 2612.14093 — Living, Governed Agent Memory in PostgreSQL (2026-12-08)
- 2612.06712 — EBM: Evolving Belief Memory for Continual Learning Agents (2026-12-04)
- 2612.30799 — DynaCAST (2026-12-18)
- 2610.41738 — Metacognitive Reliability Supervision for Efficient Agentic Search (2026-10-30)
- 2611.37216 — Redundancy Is Not Independence (2026-11-27)
- 2611.31543 — Reproducible Social Structure Emerges From Free-Form Interaction Among LLM Agents (2026-11-23)
- 2609.35591 — Language Models Act on Hidden Valence (2026-09-28)
- 2607.20082 — The Two-Process Theory of Machine Self-Report (2026-07-22)
- 2608.03361 — The Evolutionary Origin of Values (2026-08-04)
- 2611.09445 — Mechanism-Implementation Divergence in a Deployed LLM Agent Economy (2026-11-06)
- 2611.06603 — Time-Division Multiplexing: The Operational Rhythm and Temporal Organization Layer of Digital Life (2026-11-04，前轮已收录)
