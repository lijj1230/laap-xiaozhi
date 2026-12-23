#pragma once
// ============================================================
// LAAP 设备侧联网搜索（MCP 工具用；单源=必应手机版网页 b_algo 解析——
// 新闻 RSS 端点已死（2026-10-11 实测 302→首页），DDG 亦删）
//   云 LLM 经 self.web_search 调用：设备自己出网、零云配额（云端搜索仅
//   50 次/月）、零 API Key。运行在 mcp_worker 任务（run_off_main）——
//   8s 预算封顶 + 20KB 堆门禁软失败（v3.76h 教训）+ TLS ≥6KB 走 PSRAM。
// ============================================================
#include <string>
#include <mutex>

namespace laap {

class LaapSearch {
public:
  // 返回 ≤maxLen 字节知识文本（"标题：摘要；…"，按查询相关度排序）；失败/无结果返回 ""
  std::string search(const std::string& query, int maxHit = 5, int maxLen = 800);
  // 学术检索（Crossref，免密钥零配额；arXiv 现网 HTTPS 被墙，2026-12-20 实测）。
  // 英文关键词 → ≤maxPapers 篇论文（标题/一作/年份/摘要节选/DOI）；失败返回 ""
  std::string searchPapers(const std::string& query, int maxPapers = 3, int maxLen = 900);
  std::string lastError;

private:
  // 跨任务互斥（协议任务=云端工具调用 / httpd 任务=面板测试）：并发会撕裂成员
  // std::string（原版 laapNetLock 同款教训——String 撕裂=堆损坏+莫名重启）；
  // 拿不到锁降级为"本次放弃"，不长等（调用方含会阻塞对话的协议任务）
  std::mutex mux_;
};

extern LaapSearch laapSearch;

}  // namespace laap