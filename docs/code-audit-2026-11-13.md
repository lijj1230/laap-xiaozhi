# 代码审计与修复（2026-11-13）

范围：`components/consciousness/`（LAAP 意识移植全部源码）+ `main/laap_mcp_tools.cc`、
`main/laap_web.cc`、`main/main.cc`、`main/mcp_server.cc` 中的 LAAP 集成点。
上游 xiaozhi-esp32 主体（92k 行）不在本次范围内。

## 高严重度（可导致 panic / 堆损坏）

1. **情景记忆整读整写需要连续内部大块内存**
   `episodes.jsonl` 涨到几十 KB 后，`std::string` 整文件读入/重写每次都要 2 倍容量的
   连续内部堆；长会话（云 WS TLS + 音频缓冲）后内部最大块实测只剩 ~28KB，分配失败在
   `-fno-exceptions` 下直接 abort（panic）。涉及 `begin` 净化、`reloadWork`、权重淘汰、
   `moodApply`/`applyTidyOps`/`rememberBoost`。
   修复：整文件读走 `fs_read_alloc`（PSRAM）；重写结果在 PSRAM `PsBuf` 拼装后用新增的
   `fs_write_buf` 原子落盘；单条情景记忆落盘上限 400B。`/api/chat` 与晨间整理素材输出
   增加 12KB 预算（丢最旧行），避免响应串本身再次撑爆内部堆。

2. **`LaapSkills` 跨任务无锁**
   心跳任务 `hit()/teach()/save()` 与 httpd 面板 `/api/prompt` 的 `promptLine()` 并发读写
   `std::string` 成员 → 堆损坏。修复：整类加互斥锁（与 `LaapRules` 同模式）；装载时清洗
   盘上历史毒字节；`hit` 仅在计数实际增加时落盘（减少 flash 磨损）。

3. **`Cognition` 目标表跨任务无锁**
   `intent(0)` 在协议任务 `recall`、httpd `/api/prompt` 读，心跳 `addIntent/dropIntent` 写。
   修复：`intentsMux_` 递归互斥；`intent()` 改为按值返回；`intentCount/intentsLine` 加锁。

4. **搜索 302 重定向 Location 释放后使用**
   `esp_http_client_get_header` 返回的是 client 内部缓冲指针，旧代码先 `cleanup()` 再
   构造 `std::string loc`。修复：cleanup 前拷贝。

## 中严重度（功能错误 / 数据错位）

5. **`applyTidyOps` 行号口径不一致**：第一遍计行会裁掉前后空白/CR，第二遍不裁直接
   `lineno++`。CRLF 或纯空白行会让删除行号整体错位，删错记忆。修复：两遍使用同一裁剪口径。

6. **重启后 30 分钟保守期失效**：`Cognition::begin` 把 `lastUserMs` 填成开机时刻，
   `owner_recent()` 的 `lastUserMs==0` 哨兵永远不成立 → 重启满 5 分钟即可能独白/提醒。
   修复：开机置 0；`tick` 中把 0 视为"本次开机还没人说话"，不算独处。

7. **晨间整理堆门禁过严**：门禁 50KB，但长会话后内部最大块只有 ~28KB，导致晨间整理
   在设备跑了一整天后必然跳过。修复：门禁降到 20KB，输出侧由 12KB 预算兜底。

8. **UTF-8 清洗误判**：`0xF1-0xF3` 的合法四字节首字节被当成非法；`0xF5-0xFF` 处理不完整；
   且未拒绝过长编码/超范围码点。修复：重写首字节分类与码点校验（兼容代理区/非字符）。

9. **云端/盘上文本未统一清洗**：`addIntent`、`teach_skill`、`apply_rules`、`setSemantic`、
   相机描述、晨间整理四段在写入 JSON/落盘前可能带非法 UTF-8。修复：统一走
   `sanitize_utf8`（技能/规则装载时也清洗历史数据）。

10. **`/api/config` POST 只读一次 socket**：慢客户端/分片请求可能只拿到部分 body。
    修复：按 `content_len` 循环读。

## 低严重度 / 加固

- MCP `get_status` 描述里"注意到自己说了『我想…』就去调 add_intent"属于自指触发，
  与已修复的调用死循环同源，已删除；保留"用户明确要求记住/研究"这一用户侧触发。
- 心声/独白/提醒模板文本经 `sanitize_utf8 + utf8_cut` 后再挂 `pending_say`，避免
  `snprintf` 截断在汉字中间产生非法 UTF-8 JSON。
- `parse_wt` 时钟回拨时按"新鲜"处理，避免整库被误判过期淘汰。
- 心跳任务栈 8KB→10KB（晨间整理路径局部数组约 3KB，余量偏紧）。
- `fs_size` 的 `ftell` 负值保护。

## 验证状态

- `idf_build5.bat` 全量编译通过：`BUILD_RC=0`（2026-11-13 14:57），无新增 warning。
- 串口 COM3 当前不存在、面板 192.168.101.9 不可达：**本次未能烧录与实机验证**。
  设备接回后需复验：开机计数/净化、`/api/chat`、记忆召回、晨间整理、搜索 302/正常结果。

## 未处理（需产品决策）

- 搜索准确度上限仍受必应 HTML 抓取限制；可选接入摘要级 API（Tavily 1000 次/月免费等），
  需用户拍板是否在设备上保存 key（当前设计原则：设备零密钥）。