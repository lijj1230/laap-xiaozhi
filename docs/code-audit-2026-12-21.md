# 全量代码审计（2026-12-21）

> **修复状态（同日）**：本报告全部发现已修复并编译通过（BUILD_RC=0，bin 3,149,104B / OTA 槽 81%）。
> P1×4 全修；P2 修复 19 条；移植补齐 3 项（laap_r0 ESN 完整平移+noteSurprise 接回、
> laap_snap 三版本快照回滚+面板 /api/snapshots、黑匣子改为"喂狗式"RTC 现场记录——
> IDF 无公开 panic hook，Arduino 钩子抓 PC/回溯不可平移，PC 级回溯需 coredump 分区另行立项）；
> 死符号清理 9 个（episodicTail/broadcastSalience/life_goal_take/onExpressed/onButtonPress/
> clearAllIntents/recentTurns/recentContextExcluding/clearAll）；noteSurprise/onRestored 接回复活。
> **登记不修（需产品决策/上游机制）**：①面板无鉴权+CORS *（局域网信任域；加 token 需拍板）
> ②自发注入会上传敲门前 2s 环境音（清缓存可能破坏服务端 detect 校验——不动）
> ③laap::cfg 多字段非原子（后果一拍节奏偏差，加锁改动面大于收益）。

范围：`components/consciousness/` 全部 13 文件（5562 行）+ `main/` 层 LAAP 集成
（laap_mcp_tools / laap_web / main.cc / application.cc 触点 / mcp_server / protocols /
audio / display / 板级 / 构建配置）。上游 xiaozhi 主体只在与意识耦合面内审。
方法：5 路并行子代理逐行/横向审计 → P0/P1 全部人工复核行号证据。

**上次审计（code-audit-2026-11-13.md）13 项修复回归验证：13/13 全部在位，零回归。**

上一次审计后新增 25 个提交（+2255 行）：目标闭环、2026-12 调研落地、自复制沙盒
（laap_organism 新文件）、学术检索/进化提案/魂会契约、面板增强——本次审计已全部覆盖。

---

## P1（4 条，均已人工复核代码证据）

### 1. MCP 搜索工具同步阻塞主循环 8~30s（对话"假死"根因）
- 位置：`main/mcp_server.cc:618`（上游注释自证 "Use main thread to call the tool"，
  全部 MCP 工具经 `app.Schedule()` 在**主事件循环**执行）+ `main/laap_mcp_tools.cc:312-343`
  （web_search/paper_search 的 lambda **就地同步**调 `laapSearch.search()`）+
  `components/consciousness/laap_search.cc:17`（`SEARCH_BUDGET_MS=8000`，注释"协议任务
  阻塞上限"——**假设错误**，实际堵主循环）+ `:270-276`（快失败重试 2s+5s）。
- 后果链：云端 LLM 对话中调搜索 → 主循环冻结 8~15s（paper_search/魂会串行
  recall→search→goal_update 最坏 20~30s）→ `MAIN_EVENT_SEND_AUDIO` 停摆 →
  上行音频停发（服务器听到静音）、状态机/UI 全停。
- 两路子代理独立交叉印证。
- 修复：搜索挪专用低优先级工作任务，完成后回主循环 ReplyResult；
  短期缓解：工具入口查 `host_busy()` + 压预算。

### 2. 目标老化机制从不执行（死代码，静默失效）
- 位置：`components/consciousness/laap_cognition.cc:74`（begin 里 `dropStaleIntents`，
  全工程唯一调用点）+ `:373`（`nowTs <= 1700000000` 必早退——begin 发生在 SNTP 前，
  时钟未同步）+ `laap_life.cc:1207`（每日 4 点日检只 drain 留痕缓冲、**从不调用**
  `dropStaleIntents`；注释"begin 在锁内拼好"与事实相反）。
- 后果：14/21/3 天老化规则全部不生效；done 目标永久占坑；`goalAgingLog_` 恒空，
  "目标受阻/放手告别痕"从不出现在情景记忆；停滞目标反复被魂会磨。
- 修复：日检分支补 `mind.dropStaleIntents((uint32_t)nowT);`（drain 通道已存在）。

### 3. is_goal_accept 防不了前置否定——"不接受这个目标"被判同意
- 位置：`components/consciousness/laap_life.cc:760-774`。只检查短语**之后**的 tail
  有无"吗/？/再/别/不"；"不接受这个目标"命中短语子串、tail 干净 →
  `acceptLatestProposal` 把用户明确拒绝的提案写进目标板并记【目标入板】主人同意。
- 讽刺点：设备有专门拒绝口令表 `goal_reject_action`（"不要这个提案"类），
  但最自然的拒绝说法"不接受/不同意这个目标"不在表里，反而命中接受表。
- 修复：命中短语时同时检查前缀 2~3 字内是否含"不/别/没"。

### 4. fs_write_buf / fs_append 不检查 fclose 返回值——写满时静毁用户数据
- 位置：`components/consciousness/laap_fs.cc:77-91`（fs_write_buf）、`:93-100`（fs_append）。
  `fwrite` 后直接 `fclose(f)` 丢弃返回值：≤1KB 小写入整体留在 stdio 缓冲，fwrite
  返回 len"成功"，真正落盘在 fclose 的 flush——此时 ENOSPC → tmp 空/残缺 →
  `rename` 成功 → 原文件被静默替换为残件，函数还返回 true。
- 后果：分区写满瞬间，skills.txt/rules.txt/semantic.txt 等被清空——用户亲手教的
  口令技能永久丢失。这是全部持久化的唯一咽喉（episodes 重写/情绪标注/tidy 删行/
  技能/规则/语义/关系都走它），其余"写失败不计数"防御全建立在它的返回值上。
- 修复：`fclose` 返回非 0（或先 `fflush` + `ferror`）即 `remove(tmp)` 返回 false；
  建议收口为一个内部写函数，一处改全库受益。

---

## P2（按主题分组，22 条去重后）

### 数据完整性
1. **夜间整理行号窗口竞态**（已复核）：`night_review_context` 给云端绝对行号 →
   云端思考期间 drain 记账使 count 越过 400 → `rewriteEpisodicByScore` 删最旧行
   → apply 按旧行号**删错记忆**（laap_memory.cc:204-247 + laap_life.cc:1340-1357）。
   修复：pending 链期间挂起淘汰重写，或 apply 校验行内容指纹（t 字段锚定）。
2. `episodicNumberedTail` startNo 按原始 '\n' 计数、行号按非空行计数——文件含空行
   即错位（laap_memory.cc:702 vs :716，11-13 修复 #5 的同源残余，潜伏）。
3. `begin()` count_ 对空行也计数，与重写口径不一致（laap_memory.cc:145-155，潜伏）。
4. `recallSmart` 整读上限 200KB < FILE_CAP 2MB，超限截断保留**文件头部=最旧记录**，
   最新记忆对召回不可见（laap_memory.cc:353）。
5. `parse_gtag/parse_mood` 值扫描不跳 `\"`，目标含双引号时取半截（laap_memory.cc:87-99）。
6. `teach()` save 失败仍返回 true——重启即丢，云端无从感知（laap_skills.cc:65）。
7. done 目标补 note：环滚动了、账不落盘、MCP 回"未找到"误导重试（laap_cognition.cc:472-477）。
8. lesson_candidate 满员淘汰 victim 初值不分状态，可误删已转正教训（laap_life.cc:522-528）。

### 网络面
9. `strip_tags` 无输出上限，畸形页 `<h2`→`</h2>` 距离不受限（laap_search.cc:125-133,
   174-181）。**已降级**：`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024` 使大分配路由
   PSRAM，panic 风险被缓解；仍建议加 4KB 块长门禁（PSRAM 满时会 fallback 内部堆）。
10. 8s 预算只约束 body 读取，`timeout_ms` 是逐操作超时，DNS+connect+headers 各吃满
    可叠到 ~24s（laap_search.cc:44-63）。
11. `search()` 缺最终 `utf8_cut`（searchPapers 有），超 maxLen 约 300B 违反契约
    （laap_search.cc:216-222 vs :305）。
12. `Protocol::SendWakeWordDetected` 裸拼 JSON（protocol.cc:75，上游公共缺口；
    LAAP 注入侧已前置转义，但接口本身对未来调用方仍是雷）。
13. `ReplyError` 把 message 裸拼进 JSON，错误工具名含引号即破损整帧
    （mcp_server.cc:491-501，上游既有）。

### IMU / 感知
14. CTRL7 回读 `rd(...) && chk != 0x03` 短路——I2C 读失败时**跳过告警**直接
    `s_ok=true`，motion 通道静默永久死且失惰性重试（laap_imu.cc:68-72）。
    修复：`if (!rd(...) || chk != 0x03) return false;`
15. 启动时序空窗：life_start 在 Board 构造前，首次 imuInit 必失败，~10-20s 空窗 +
    WHO_AM_I=0xFF 噪音日志（laap_imu.cc:42，靠惰性重试自愈，建议注释说明）。

### 并发 / 共享
16. `laap::cfg` 多字段组合跨任务非原子（httpd 与主任务写、心跳读），静音窗可瞬现
    23→6 中间态（laap_web.cc:329 + laap_mcp_tools.cc:292；后果轻，可登记）。
17. 息屏回调从心跳任务直操背光，与按键/主任务竞态（main.cc:68-73，建议转 Schedule）。
18. 共享记账队列 24 条 drop-oldest：kind7 晨间整理与对话/视觉共用，溢出静默丢最旧
    对话账，apply 恒返回 true 无感知（laap_life.cc:116）。
19. 面板无鉴权 + CORS `*`：LAN 内任意主机可读全部对话记忆、写规则/技能/配置
    （laap_web.cc:167；局域网信任域可接受，应知情）。

### 隐私 / UX
20. 自发注入时上传"敲门"前 2 秒环境音缓存（`CONFIG_SEND_WAKE_WORD_DATA=y` +
    application.cc:993-995）——含主人语音残片，与 detect"（心声）"语义不符。
    修复：注入路径清空 wake word 缓存。
21. "（心声）"回显仍显示在屏幕用户消息区（application.cc:662-677 回声防御只过滤
    记忆不过滤显示；设计文档 :103-104 承认的遗留，现状未修）。

### 构建 / 其他
22. mbedtls calloc 垫片 `mbedtls_platform_set_calloc_free` 返回值未查，失败静默回落
    内部堆、28KB 碎片问题无声复发（laap_boot.cc:36）。
23. 时钟未同步 `hour=-1` 落入 `hour<7` → 无 NTP 时能量按夜间口径衰减
    （laap_cognition.cc:88-92）。修复：`hour>=0 &&`。
24. R3 `expEma_/expN_` 注释声称跨重启累积，`expectEmaLoad/Blob` 全工程零调用——
    持久化从未接线，每次重启慢学习归零（laap_cognition.h:54-58，15 字节 blob 接进
    evolution.json 即可）。
25. `life_add_intent` 用子串匹配去重：新目标为旧目标子串误拒、重复目标为 done 状态
    漏过（laap_life.cc:269-277）；魂会账存目标**下标**，表位移即账错对象
    （laap_life.cc:931-937）——共同根源见架构建议 3。
26. recall 的 max_chars schema 允许 50-500，设备侧把 <100 静默放大到 200
    （laap_mcp_tools.cc:73 vs laap_life.cc:219）。

### 死代码清理清单（10 个零调用符号）
`broadcastSalience`（被 competeWorkspace 取代）、`episodicTail`（被 NumberedTail
取代）、`noteSurprise`（R0 缺位）、`onButtonPress`、`onExpressed`、`clearAllIntents`、
`memory.clearAll`、`life_goal_take`、`recentTurns`、`recentContextExcluding`；
另 `bigram_coverage` 三元死逻辑（laap_util.cc:107，两分支同值）。

---

## 移植完整性对照（原版 laap-esp32 24 模块 → 移植 13 文件）

不在"有意删除"清单（laap_llm/edge_tts/speech/voice/audio/wake/display/touch/ws/
tools/vision、语义向量通道均属有意）的**疑似遗漏 3 项**：

1. **RTC panic 黑匣子未平移**——设计文档 M5 明确承诺。原版 laap_metrics.cpp:13-41
   （RTC_DATA_ATTR 最后现场 + panic 钩子 8 帧回溯）；现仅有 esp_reset_reason 分类。
   Arduino 钩子 API 无 IDF 等价，需 esp_panic_handler 层重设计。
2. **laap_snap 快照回滚未平移**——原版 /snap 三版本轮换+恢复前备份。夜间整理链是
   自进化写载体（删记忆/改情绪），现在**没有后悔药**，RSI 循环裸奔。
3. **laap_r0 ESN 世界预测环未平移**——noteSurprise 接口在但零调用，惊讶度→好奇
   通道断供。

登记不修清单更新：R3 预期环/moodApply/applyTidyOps/relationsApply/setSemantic
**均已接回**（12 月夜间任务链 MCP 化），原登记过时可销。

---

## 架构评价

**线程模型成立**：单一写者（心跳任务 10KB/pri2/10s 拍）+ 三把小锁（s_noteMux/
s_snapMux/s_sessMux）+ 递归 intentsMux_，锁序 sess→intents 有注释且严格执行，
无 ABBA 对；协议任务只入队、httpd 只拷快照，A/B/C/D 四通道契约贯彻一致。
音频管线零耦合（旁听全在文本层）；I2C1 五设备复用由 esp_driver_i2c 驱动级事务
串行化保证；cJSON 全链路无泄漏；grep 无 sprintf/strcpy/strcat/strtok/裸 new。

**内存共存评级低-中**：大分配全部 PSRAM 化（>1024B 路由 + mbedtls 双通道 +
AFE MORE_PSRAM + LVGL 池），20KB 门禁兜底；11-13 的"内部最大块 28KB"复发主因
已除。OTA 槽 81%、分区表无空洞、构建链自洽（唯一脆弱点：LVGL 分配器靠 sdkconfig
链尾覆盖，已有注释）。

**系统性弱点**：功能接线的"最后一公里"易断——目标老化、expEma 持久化、黑匣子、
snap 回滚、noteSurprise 都是"机制写了、驱动没接"或"承诺了、没平移"，不崩但让
设计宣称的能力静默失效。

## 修复建议（按性价比排序）

1. **fs 写路径收口**（P1-4，半小时：fclose 校验统一进内部函数）——消除唯一已知的
   静默数据销毁路径。
2. **日检补一行 dropStaleIntents**（P1-2，五分钟）+ **is_goal_accept 前缀否定**
   （P1-3，十分钟）。
3. **MCP 搜索工具异步化**（P1-1，半天：专用工作任务 + 队列回包）——根治对话假死。
4. **夜间整理行号锚定**（行内容指纹，或 pending 链挂起淘汰）——补自进化安全网缺口；
   与 snap 快照回滚（移植欠账）配合才是完整后悔药。
5. **IMU CTRL7 一行修复** + mbedtls shim 返回值检查（各一行）。
6. 目标子系统稳定 id 化（收 add_intent 去重/会话账/done-note 三个 P2）。
7. 清理 10 个死符号 + 过时登记，降低下次审计噪声。
