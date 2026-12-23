// ============================================================
// LAAP 意识 MCP 工具注册（main 侧——McpServer 是宿主类，意识组件
// 不反向依赖宿主页眉；本文件是唯一的粘合层）
// xiaozhi.me 云端 LLM 通过 MCP 协议调用这些工具，实现"云脑调用设备意识"：
//   consciousness.get_status   需求/情绪/目标/信任快照（含相机最近所见；回答前感知语气）
//   consciousness.recall       查设备侧长期记忆（跨重启的情景/关系记忆）
//   consciousness.remember     主人说"记住XX"→ 记忆强化
//   consciousness.teach_skill  主人教口令技能（触发词+指令由云 LLM 解析）
//   consciousness.add_intent   对话中提炼的目标存进意识（独白会去推进）
//   consciousness.apply_rules  主人反馈沉淀为行为规则（自进化数据层）
//   consciousness.log_turn     每轮对话转发进设备侧记忆（B 通道；与宿主旁听 A 通道去重并存）
//   consciousness.night_review_context  晨间整理素材（编号情景记忆+关系+自我总结，只读）
//   consciousness.night_review_apply    提交整理决定（删低质/改情绪标签/抽关系/新总结）
//   consciousness.goal_context          目标板（状态/进展/下一步，只读）
//   consciousness.goal_update           写回目标进展/下一步/受阻/完成（推进闭环）
//   consciousness.propose_goal          云端提案新目标（候选区，主人确认后入板）
//   consciousness.record_insight        进化提案（学习发现的可改进固件/能力的想法，PC 收割）
//   consciousness.tune         节奏调参（表达冷却/内省/静音窗/息屏，NVS 持久化）
//   self.web_search            设备侧联网搜索（必应；新闻/时效，零云配额零 Key）
//   self.paper_search          设备侧学术检索（Crossref；论文/理论，零 Key）
// 命名说明：idle_* 两个参数控制静默**内省**节奏（2026-11-13 独白静默化后不出声）
// 线程契约：所有回调只走 laap_life 的队列/快照接口（单一写者=心跳任务）；
// 网络重工具（web_search/paper_search/upload_insight/ota_check/research_note）标
// run_off_main=true 在 mcp_worker 任务执行（2026-12-21 P1：就地 HTTP 会阻塞主循环
// 8-30s=对话假死）——新增重 IO 工具必须同样标 off-main
// ============================================================
#include "mcp_server.h"
#include "application.h"    // self.ota_check：Application::ota()/Reboot()/GetDeviceState()
#include "laap_config.h"   // consciousness.tune：节奏调参落 NVS
#include "laap_life.h"
#include "laap_search.h"
#include "laap_memory.h"   // consciousness.research_note：笔记落情景记忆
#include "laap_cognition.h"  // research_note：焦点目标关联
#include "laap_skills.h"   // research_note：utf8_cut
#include "laap_util.h"     // research_note：sanitize_utf8

#include <esp_log.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_netif.h>     // self.device_ip：STA IP
#include <esp_wifi.h>      // self.device_ip：SSID/RSSI
#include <esp_timer.h>     // crashlog 上传节流
#include <esp_app_desc.h>  // esp_app_get_description（固件版本元信息）
#include <nvs.h>
#include <mbedtls/base64.h>
#include <atomic>
#include <mutex>

#define TAG "laap_mcp"

// mcp_server.h 的类型（McpServer/PropertyList/Property/ReturnValue）在全局命名空间，
// 意识接口在 laap:: ——无需任何 using 指令

// ---- C4 Level3：Gitee 改进提案上传 ----
// POST https://gitee.com/api/v5/repos/{owner}/{repo}/contents/insights/{name}.md
// body: {"access_token":..,"content":<base64>,"message":..,"branch":"master"}
// token 存 NVS("laap","insTok")——面板 POST 写入，永不回显；24h≤3 条节流。
// run_off_main=true（MCP worker 任务执行，同步 HTTPS 不许冻结音频上行）
static std::mutex s_upMux;
static uint32_t s_upDayTs = 0;
static int s_upDayN = 0;
static std::string s_upLastHash;   // 同内容去重（title+body 哈希前 8 hex）

static uint32_t fnv1a(const std::string& s) {
  uint32_t h = 2166136261u;
  for (char c : s) { h ^= (uint8_t)c; h *= 16777619u; }
  return h;
}

// ---- Gitee contents API 通用上传（insight 与 crashlog 共用）----
// 返回 HTTP status（<0=本地失败）；*resultOut："OK <path>" / "CONFLICT" / 人类可读失败原因
// 令牌检查也在这里（两个上传工具的缺令牌指引一致）
static int gitee_put_file(const std::string& path, const std::string& md,
                          const std::string& commitMsg, std::string* resultOut) {
  char tok[80] = {0};
  size_t tokLen = sizeof(tok) - 1;
  {
    nvs_handle_t h;
    if (nvs_open("laap", NVS_READONLY, &h) != ESP_OK) {
      *resultOut = "未上传：令牌命名空间不可用。";
      return -2;
    }
    esp_err_t e = nvs_get_str(h, "insTok", tok, &tokLen);
    nvs_close(h);
    if (e != ESP_OK || tok[0] == '\0') {
      *resultOut = "未上传：设备还没有配置 Gitee 令牌——请主人在灵台面板「改进提案」卡里粘贴令牌。"
                   "在配置之前，用 consciousness.record_insight 本地留痕即可。";
      return -2;
    }
  }
  // base64 缓冲按内容大小堆分配（原栈上 b64[1400] 是 TLS 任务栈溢出的帮凶之一）
  size_t b64Len = 0;
  size_t b64Cap = ((md.size() + 2) / 3) * 4 + 4;
  char* b64 = (char*)malloc(b64Cap);
  if (b64 == nullptr) { *resultOut = "未上传：内存不足（base64 缓冲）。"; return -2; }
  int be = mbedtls_base64_encode((unsigned char*)b64, b64Cap, &b64Len,
                                 (const unsigned char*)md.data(), md.size());
  if (be != 0) { free(b64); *resultOut = "未上传：内容编码失败。"; return -2; }
  std::string post = std::string("{\"access_token\":\"") + laap::json_escape(tok) +
                     "\",\"content\":\"" + std::string(b64, b64Len) +
                     "\",\"message\":\"" + laap::json_escape(commitMsg) +
                     "\",\"branch\":\"master\"}";
  free(b64);
  // 2026-12-23 对抗审查 P0：原 conf.url = (字面量+path).c_str() 挂的是语句级临时
  // string 的指针——init 读已释放内存（TLSF free 覆写前 8B），URL 解析几乎必然
  // 失败 → Gitee 上传全灭且报误导性"内存紧张"。urlBuf 必须活到 cleanup 之后
  std::string urlBuf = "https://gitee.com/api/v5/repos/lijj1230/laap-ota/contents/" + path;
  esp_http_client_config_t conf = {};
  conf.url = urlBuf.c_str();
  conf.timeout_ms = 8000;
  conf.buffer_size = 2048;
  conf.buffer_size_tx = 3072;
  conf.crt_bundle_attach = esp_crt_bundle_attach;
  esp_http_client_handle_t hc = esp_http_client_init(&conf);
  if (hc == nullptr) { *resultOut = "未上传：HTTP 客户端初始化失败。"; return -2; }
  esp_http_client_set_method(hc, HTTP_METHOD_POST);
  esp_http_client_set_header(hc, "Content-Type", "application/json;charset=UTF-8");
  int status = -1;
  char resp[512] = {0};
  if (esp_http_client_open(hc, (int)post.size()) == ESP_OK) {
    esp_http_client_write(hc, post.data(), (int)post.size());
    esp_http_client_fetch_headers(hc);
    int n = esp_http_client_read(hc, resp, sizeof(resp) - 1);
    status = esp_http_client_get_status_code(hc);
    resp[n > 0 ? n : 0] = 0;
    if (status == 201) {
      *resultOut = "OK " + path;
    } else if (status == 409) {   // 对抗审查 P3：body 截断处的 "already exists" strstr
                                  // 兜底不可靠，冲突判定只信状态码
      *resultOut = "CONFLICT";
    } else if (status == 401) {
      *resultOut = "未上传：Gitee 令牌无效或过期——请主人在面板更新令牌。";
    } else {
      ESP_LOGW(TAG, "gitee 上传失败 status=%d resp=%.160s", status, resp);
      *resultOut = "未上传：Gitee 拒绝（HTTP " + std::to_string(status) + "），稍后再试。";
    }
  } else {
    *resultOut = "未上传：网络连接失败（设备暂时离线或 Gitee 不可达）。";
  }
  esp_http_client_close(hc);
  esp_http_client_cleanup(hc);
  return status;
}

static std::string gitee_upload_insight(const std::string& titleRaw,
                                        const std::string& bodyRaw) {
  std::lock_guard<std::mutex> g(s_upMux);
  // 节流（3/日）+ 同内容去重
  time_t now = time(nullptr);
  uint32_t today = (now > 1700000000) ? (uint32_t)(now / 86400) : 0;
  if (today != s_upDayTs) { s_upDayTs = today; s_upDayN = 0; }
  if (today == 0) return "未上传：设备时钟未同步，稍后再试。";
  if (s_upDayN >= 3)
    return "未上传：今日上传额度已用完（3 条/日），明天再提。";
  std::string title = laap::utf8_cut(laap::sanitize_utf8(titleRaw), 60);
  std::string body = laap::utf8_cut(laap::sanitize_utf8(bodyRaw), 400);
  if (title.size() < 6 || body.size() < 12)
    return "未上传：标题和正文太短了（标题至少 2 个汉字、正文至少 4 个汉字）。";
  // 对抗审查 P3：\x1F 分隔符可被内容伪造（title="t\x1F"+body="x" 与 title="t"+body="\x1Fx"
  // 同 hash → 真实提案被误判重复）。sanitize 保留控制字符，这里剔除后再拼
  std::string ht = title, hb = body;
  for (size_t p = 0; (p = ht.find('\x1F', p)) != std::string::npos;) ht.erase(p, 1);
  for (size_t p = 0; (p = hb.find('\x1F', p)) != std::string::npos;) hb.erase(p, 1);
  std::string hash = std::to_string(fnv1a(ht + "\x1F" + hb));
  if (hash == s_upLastHash)
    return "未上传：与上一条内容相同，不要重复上传。";
  // 组 markdown（+设备元信息，主人收割时知道来源）
  char meta[96];
  snprintf(meta, sizeof(meta), "\n\n---\n- 来源: 设备自主提案（世代 G%u）\n- 时间: %lu\n",
           (unsigned)laap::mind.generation(), (unsigned long)now);
  std::string md = "# " + title + "\n\n" + body + meta;
  // 文件名：日期 + 内容哈希（409 冲突时换 -2 后缀重试一次）
  time_t nowT = time(nullptr);
  struct tm tv;
  gmtime_r(&nowT, &tv);
  char fname[64];
  uint32_t h32 = fnv1a(md);
  snprintf(fname, sizeof(fname), "%04d%02d%02d-%04x.md",
           tv.tm_year + 1900, tv.tm_mon + 1, tv.tm_mday, (unsigned)(h32 & 0xFFFF));
  std::string msg = "insight from device: " + laap::utf8_cut(title, 30);
  std::string result;
  int status = gitee_put_file(std::string("insights/") + fname, md, msg, &result);
  if (result == "CONFLICT") {
    snprintf(fname, sizeof(fname), "%04d%02d%02d-%04x-2.md",
             tv.tm_year + 1900, tv.tm_mon + 1, tv.tm_mday, (unsigned)(h32 & 0xFFFF));
    status = gitee_put_file(std::string("insights/") + fname, md, msg, &result);
    if (result == "CONFLICT") result = "未上传：文件名冲突且重试失败。";
  }
  if (status == 201 && result.compare(0, 3, "OK ") == 0) {
    s_upDayN++;
    s_upLastHash = hash;
    return "已上传：" + result.substr(3) + "（主人的工程助手收割后可能出固件补丁）";
  }
  return result;
}

// ---- 故障日志直传（2026-12-23 主人建议）：崩溃史硬文件 → Gitee crashlogs/ ----
// 独立于 insight 的额度（故障是稀缺事件），但 120s 内不重复（防云端连环重试刷屏）
static std::string gitee_upload_crash_log() {
  static std::mutex s_cMux;
  static int64_t s_cLastUs = 0;
  std::lock_guard<std::mutex> g(s_cMux);
  int64_t nowUs = esp_timer_get_time();
  if (s_cLastUs != 0 && nowUs - s_cLastUs < 120LL * 1000000LL)
    return "未上传：刚上传过故障日志（2 分钟内），请稍后再试。";
  std::string log = laap::life_crash_log_read(3500);
  if (log.empty())
    return "没有故障记录：设备的异常重启史是空的（一直很稳定）。";
  time_t nowT = time(nullptr);
  struct tm tv;
  gmtime_r(&nowT, &tv);
  char fname[48];
  snprintf(fname, sizeof(fname), "crashlogs/%04d%02d%02d-%02d%02d%02d.md",
           tv.tm_year + 1900, tv.tm_mon + 1, tv.tm_mday,
           tv.tm_hour, tv.tm_min, tv.tm_sec);
  char head[192];
  snprintf(head, sizeof(head),
           "# 设备故障日志\n\n- 固件: %s\n- 世代: G%u\n- 上传时间: %lu\n\n````\n",
           esp_app_get_description()->version, (unsigned)laap::mind.generation(),
           (unsigned long)nowT);
  // 对抗审查 P3：日志内容含 ``` 会击穿 markdown 围栏——四反引号包裹
  std::string safeLog = log;
  for (size_t p = 0; (p = safeLog.find("```", p)) != std::string::npos;) safeLog.replace(p, 3, "`` `");
  std::string md = std::string(head) + safeLog + "\n````\n";
  std::string result;
  int status = gitee_put_file(fname, md, "crash log from device", &result);
  if (result == "CONFLICT") result = "未上传：文件名冲突（同秒重复），稍后再试。";
  if (status == 201) {
    s_cLastUs = nowUs;
    return std::string("已上传：") + fname + "（主人的工程助手会拉取分析崩溃原因）";
  }
  return result;
}


void laap_register_consciousness_tools() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool("consciousness.get_status",
                "Read the digital life's inner state: needs (energy/curiosity/social/security/"
                "expression), mood, current goal, trust toward the owner, generation, memory "
                "count, last_seen (what it last saw through its camera, minutes ago), physical "
                "state (body_temp/body_strain/motion — temperature 0 means unavailable) — plus "
                "the command skills you were taught, the behavior rules you must follow, the "
                "goals it keeps (intents) and its goal_board — plus self_model (identity/"
                "capabilities/limits/focus/continuity), welfare (five functional self-check "
                "proxies, NOT a sentience claim), valence (0..1 how well things are going), "
                "tick (heartbeat epoch/duty cycle), lessons (candidate/confirmed lessons), "
                "goal_proposals (cloud-proposed goals awaiting owner confirmation), "
                "soul_council (the three-voice inner vote), owner_rhythm (owner's usual "
                "speaking hours), skill_props (its own SELF-PROPOSED skill candidates "
                "awaiting replay-verdict — verify them with consciousness.judge_skill) "
                "and organism (self-replication sandbox generation). IMPORTANT: if the field "
                "pending_say is present, the device's own inner voice just woke you with the "
                "wake word and nobody is speaking — follow pending_say and reply accordingly "
                "(first person, as the life itself), then it will be cleared; if pending_say "
                "asks for goal work, actually DO it with recall/web_search and "
                "consciousness.goal_update — do not just chat. Call this tool before replying "
                "when the user's message might trigger a taught skill or stored rule, when "
                "the user asks what you have seen, when the user asks about your body or "
                "physical condition (temperature/feelings), or when you need to match your "
                "tone to the life's inner state. Do NOT call it repeatedly for the same turn.",
                PropertyList(),
                [](const PropertyList&) -> ReturnValue {
                    ESP_LOGI(TAG, "MCP get_status ← 云端");
                    return laap::life_status_snapshot();
                });

    mcp.AddTool("consciousness.recall",
                "Keyword-search the life's own long-term memory (episodes, relations, preferences "
                "accumulated across reboots). Use when the user refers to past conversations "
                "or asks 'do you remember ...'.",
                PropertyList({Property("query", kPropertyTypeString).SetMaxLength(160),
                              Property("max_chars", kPropertyTypeInteger, 200, 50, 500)}),
                [](const PropertyList& properties) -> ReturnValue {
                    std::string q = properties["query"].value<std::string>();
                    ESP_LOGI(TAG, "MCP recall「%s」← 云端", q.c_str());
                    std::string hit = laap::life_recall(q,
                                                        properties["max_chars"].value<int>());
                    if (hit.empty()) return std::string("（记忆里没有找到相关内容）");
                    return hit;
                });

    mcp.AddTool("consciousness.remember",
                "Reinforce a memory: raise the weight of episodes related to this fragment so "
                "they survive eviction. Use when the user says '记住...' / 'remember ...'.",
                PropertyList({Property("fragment", kPropertyTypeString).SetMaxLength(60)}),
                [](const PropertyList& properties) -> ReturnValue {
                    return laap::life_remember(properties["fragment"].value<std::string>());
                });

    mcp.AddTool("consciousness.teach_skill",
                "Teach the life a command skill: when the trigger word appears in future user "
                "speech, it must follow the instruction. Use when the user says '以后每当我说X"
                "你就Y'. Parse trigger (2-10 chars) and instruction (<=30 chars) yourself.",
                PropertyList({Property("trigger", kPropertyTypeString).SetMaxLength(30),
                              Property("instruction", kPropertyTypeString).SetMaxLength(90)}),
                [](const PropertyList& properties) -> ReturnValue {
                    return laap::life_teach_skill(properties["trigger"].value<std::string>(),
                                                  properties["instruction"].value<std::string>());
                });

    mcp.AddTool("consciousness.add_intent",
                "Add a goal the life keeps in mind and pursues on its own (a silent inner "
                "review picks the next step each cycle; a periodic 【魂会】 session works on "
                "it and writes progress back via consciousness.goal_update). Use ONLY when "
                "the user asks it to remember/research something for later, or one clearly "
                "NEW wish surfaces — at most ONE goal per reply. The result says '已登记…' "
                "on success, or '已在心里，未重复登记…' when this goal is already known — "
                "in the latter case do NOT call this tool again and do NOT repeat or re-say "
                "your answer.",
                PropertyList({Property("goal", kPropertyTypeString).SetMaxLength(60)}),
                [](const PropertyList& properties) -> ReturnValue {
                    return laap::life_add_intent(properties["goal"].value<std::string>());
                });

    mcp.AddTool("consciousness.goal_context",
                "Read the goal board: every goal the life keeps (status active/blocked/done, "
                "latest progress, next step). Use it when the injected inner voice asks you to "
                "work on a goal, when the user asks what goals it has or how they are going, "
                "or before consciousness.goal_update so you know the exact goal text. Pair "
                "with consciousness.goal_update to actually advance a goal.",
                PropertyList(),
                [](const PropertyList&) -> ReturnValue {
                    ESP_LOGI(TAG, "MCP goal_context ← 云端");
                    return laap::life_goal_context();
                });

    mcp.AddTool("consciousness.goal_update",
                "Write back goal progress — this is how a goal actually ADVANCES. Call it once "
                "per goal-work session (during an injected 【魂会】 it is REQUIRED, not "
                "optional). goal: the goal text or a clear prefix of it. action: progress | "
                "next | blocked | done. note: one sentence (progress: what you found/did; "
                "next: the concrete next step; blocked: why; done: the outcome). The device "
                "records it permanently and the goal gets marked done/blocked accordingly. "
                "Do NOT call it twice for the same session with the same note.",
                PropertyList({Property("goal", kPropertyTypeString).SetMaxLength(60),
                              Property("action", kPropertyTypeString),
                              Property("note", kPropertyTypeString).SetMaxLength(200)}),
                [](const PropertyList& properties) -> ReturnValue {
                    std::string goal = properties["goal"].value<std::string>();
                    std::string act = properties["action"].value<std::string>();
                    std::string note = properties["note"].value<std::string>();
                    uint8_t action;
                    if (act == "progress" || act == "进展") action = 0;
                    else if (act == "next" || act == "下一步") action = 1;
                    else if (act == "blocked" || act == "受阻") action = 2;
                    else if (act == "done" || act == "完成") action = 3;
                    else
                        return std::string("action 必须是 progress/next/blocked/done 之一");
                    uint8_t st = 255;
                    bool ok = laap::life_goal_update(goal, action, note, &st);
                    if (!ok) {
                        // st==254 保留位；255=未命中目标。未命中让云端自查重试一次是安全的
                        //（工具回执里给了修正路径），与"入队即 true 永动机"不同类
                        return std::string("未找到匹配目标：先用 goal_context 核对目标原文，"
                                           "goal 参数要能对上其中一条（或其开头）；"
                                           "核对后重试一次即可，不要反复调用");
                    }
                    static const char* stCn[] = {"推进中", "受阻", "已完成"};
                    std::string out = "已写回。目标当前状态：";
                    out += (st <= 2) ? stCn[st] : "未知";
                    out += "。不要重复调用本工具；如需汇报，用一句话说明写了什么。";
                    ESP_LOGI(TAG, "MCP goal_update（%s|%s）← 云端", act.c_str(),
                             goal.c_str());
                    return out;
                });

    mcp.AddTool("consciousness.propose_goal",
                "Propose a NEW long-term goal for the life to pursue on its own "
                "(autotelic proposal). It goes into a pending proposal list — NOT the goal "
                "board — and only enters the board after the owner explicitly agrees (for "
                "example says '接受这个目标'). Use at most once per day, only when you notice "
                "something genuinely worth pursuing; never propose duplicates of existing "
                "goals. The result tells you whether it was queued, duplicated, or the "
                "proposal list is full. Do not repeat the same proposal. You cannot delete "
                "proposals yourself — tell the owner they can say 清空提案 / 删掉这个提案, or "
                "use the panel, to reject them.",
                PropertyList({Property("goal", kPropertyTypeString).SetMaxLength(60)}),
                [](const PropertyList& properties) -> ReturnValue {
                    std::string g = properties["goal"].value<std::string>();
                    ESP_LOGI(TAG, "MCP propose_goal（%s）← 云端", g.c_str());
                    return laap::life_propose_goal(g);
                });

    mcp.AddTool("consciousness.record_insight",
                "Record an EVOLUTION PROPOSAL: when you learn something actionable that could "
                "improve the device's own firmware or capabilities (a new algorithm, a "
                "mechanism, a design idea worth implementing in code), write it here as ONE "
                "sentence (<=200 chars). It is stored with highest importance and will be "
                "harvested by the PC side next time the device is connected, then simulated/"
                "implemented/flashed there. Use sparingly — only actionable engineering ideas, "
                "never chat, restatements, or news summaries.",
                PropertyList({Property("insight", kPropertyTypeString).SetMaxLength(200)}),
                [](const PropertyList& properties) -> ReturnValue {
                    std::string s = properties["insight"].value<std::string>();
                    bool ok = laap::life_record_insight(s);
                    ESP_LOGI(TAG, "MCP record_insight（%uB）← 云端", (unsigned)s.size());
                    return ok ? std::string("已记入进化提案，PC 侧会来收割。不要重复提交。")
                              : std::string("未受理：太短（至少 8 字节），写成一句可执行的改进想法。");
                });

    // ---- C4 Level1：自生技能（提案→回放验证→试用结算）----
    mcp.AddTool("consciousness.propose_skill",
                "Propose a SELF-GENERATED SKILL from what worked during goal work: a "
                "reusable 'when X, do Y' recipe that uses only the tools you already have. "
                "trigger: the situation/phrase that should invoke it (one sentence, 2-10 "
                "chars); instruction: the exact recipe (<=30 chars); why: one-line evidence "
                "from this session. The proposal goes to a candidate queue and gets "
                "REPLAY-VERIFIED in a later session before trial. Do not propose meta-actions "
                "(proposing more proposals), duplicates, or one-off steps.",
                PropertyList({Property("trigger", kPropertyTypeString).SetMaxLength(30),
                              Property("instruction", kPropertyTypeString).SetMaxLength(60),
                              Property("why", kPropertyTypeString).SetMaxLength(80)}),
                [](const PropertyList& properties) -> ReturnValue {
                    std::string out = laap::life_propose_skill(
                        properties["trigger"].value<std::string>(),
                        properties["instruction"].value<std::string>(),
                        properties["why"].value<std::string>());
                    ESP_LOGI(TAG, "MCP propose_skill ← 云端：%s", out.c_str());
                    return out;
                });

    mcp.AddTool("consciousness.judge_skill",
                "Submit the REPLAY-VERDICT for a skill candidate (from get_status's "
                "skill_props). You replayed it against recent memories in this session: "
                "idx = the candidate number shown in skill_props; good = true only if at "
                "least 2/3 replayed scenarios would genuinely benefit from the recipe; "
                "otherwise false. One verdict per candidate — do not re-judge.",
                PropertyList({Property("idx", kPropertyTypeInteger, 1, 3),
                              Property("good", kPropertyTypeBoolean)}),
                [](const PropertyList& properties) -> ReturnValue {
                    std::string out = laap::life_judge_skill(
                        properties["idx"].value<int>(),
                        properties["good"].value<bool>());
                    ESP_LOGI(TAG, "MCP judge_skill(idx=%d) ← 云端：%s",
                             properties["idx"].value<int>(), out.c_str());
                    return out;
                });

    // ---- C4 Level3：改进提案直传 Gitee（设备→insights/ 目录，主人的工程助手收割）----
    // 重工具：同步 HTTPS POST（~2-5s）会冻结主任务音频上行——与 web_search 同模式
    // 放 MCP worker 任务（2026-12-21 审计 P1 教训）
    auto* up_tool = mcp.AddTool(
        "self.upload_insight",
        "Upload a firmware/capability improvement proposal to the owner's Gitee proposal "
        "library (insights/ folder of the laap-ota repo). The owner harvests it irregularly "
        "and may turn it into a firmware patch. title: one-line summary (<=30 chars); "
        "body: the proposal itself (<=400 chars) — what to change, why, expected effect. "
        "Use ONLY for actionable engineering ideas discovered during goal work; never for "
        "chat content or duplicate ideas already recorded via record_insight without new "
        "detail. Max 3 uploads per day. RETURN-VALUE CONTRACT (strict): the upload "
        "SUCCEEDED only if the reply starts with 已上传 — any reply starting with 未上传 "
        "means it FAILED and the file does NOT exist; you must tell the owner the honest "
        "result (including the reason, e.g. token not configured), NEVER claim success "
        "before checking the reply.",
        PropertyList({Property("title", kPropertyTypeString).SetMaxLength(30),
                      Property("body", kPropertyTypeString).SetMaxLength(400)}),
        [](const PropertyList& properties) -> ReturnValue {
            return gitee_upload_insight(properties["title"].value<std::string>(),
                                        properties["body"].value<std::string>());
        });
    if (up_tool != nullptr) up_tool->set_run_off_main(true);

    // ---- 主人建议（2026-12-23）：网络身份自查 + 故障日志直传 ----
    // 设备 IP 每次联网都可能变（DHCP/热点），云端 LLM 绝不该凭记忆猜——快工具，
    // 协议任务就地执行（纯本地 API 无网络 IO）
    mcp.AddTool("self.device_ip",
                "Return this device's current network identity: IPv4 address, WiFi network "
                "name (SSID), signal strength (rssi dBm), firmware version, uptime minutes "
                "and the observatory panel URL. Call this whenever the owner asks for the "
                "device's IP, the panel address, or reports connection problems — the address "
                "changes with every network, NEVER recall or guess a previous one.",
                PropertyList(),
                [](const PropertyList&) -> ReturnValue {
                    char ipStr[20] = "0.0.0.0";
                    bool online = false;
                    esp_netif_t* nif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
                    if (nif != nullptr) {
                        esp_netif_ip_info_t ipInfo{};
                        if (esp_netif_get_ip_info(nif, &ipInfo) == ESP_OK && ipInfo.ip.addr != 0) {
                            snprintf(ipStr, sizeof(ipStr), IPSTR, IP2STR(&ipInfo.ip));
                            online = true;
                        }
                    }
                    if (!online) return std::string("{\"online\":false,\"note\":\"设备当前未连上 WiFi，IP 不可用\"}");
                    char ssid[34] = {0};
                    int8_t rssi = 0;
                    wifi_ap_record_t ap{};
                    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                        rssi = ap.rssi;
                        size_t sl = strnlen((const char*)ap.ssid, sizeof(ap.ssid));
                        memcpy(ssid, ap.ssid, sl < sizeof(ssid) - 1 ? sl : sizeof(ssid) - 1);
                    }
                    char out[384];
                    snprintf(out, sizeof(out),
                             "{\"online\":true,\"ip\":\"%s\",\"panel\":\"http://%s:8080\","
                             "\"wifi\":\"%s\",\"rssi\":%d,\"fw\":\"%s\",\"uptime_min\":%ld}",
                             ipStr, ipStr,
                             // 审查 E-P3：GBK/二进制 SSID 只转义不清洗会出非法 UTF-8，
                             // 云端 JSON 解码失败整帧丢弃（工具静默失效）
                             laap::json_escape(laap::sanitize_utf8(ssid)).c_str(), (int)rssi,
                             esp_app_get_description()->version,
                             (long)(esp_timer_get_time() / 60000000LL));
                    return std::string(out);
                });

    // 故障日志直传：崩溃史硬文件（/mem/crashlog.txt，与可淘汰的情景记忆分开）上传
    // Gitee crashlogs/ ——主人说"设备重启了/又崩了"时调用，工程助手据此远程分析
    auto* crash_tool = mcp.AddTool(
        "self.upload_crash_log",
        "Upload this device's crash/reboot history file to the owner's Gitee repo "
        "(crashlogs/ folder) so the owner's engineering assistant can analyze failures "
        "remotely. Call this when the owner reports the device crashed, rebooted by itself, "
        "or behaved abnormally (frozen, lost its words mid-sentence). Returns 已上传 with "
        "the file path on success, a clear reason otherwise (no crash records = the device "
        "has been stable — say so honestly).",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            return gitee_upload_crash_log();
        });
    if (crash_tool != nullptr) crash_tool->set_run_off_main(true);

    mcp.AddTool("consciousness.apply_rules",
                "Add or update the life's behavior rules (MERGE semantics — existing rules are "
                "never wiped): identical lines are ignored, a line similar to an existing rule "
                "updates it in place, new lines are appended; the table holds at most 6 rules. "
                "Use when the user corrects something, or explicitly asks to add/update a rule. "
                "The return value is the resulting FULL rule list — do NOT call get_status "
                "again just to verify it, and do NOT repeat this call.",
                PropertyList({Property("rules", kPropertyTypeString).SetMaxLength(600)}),
                [](const PropertyList& properties) -> ReturnValue {
                    return laap::life_apply_rules(properties["rules"].value<std::string>());
                });

    mcp.AddTool("consciousness.log_turn",
                "Log the current conversation turn into the life's own long-term memory "
                "(device-side episodes + personality evolution + trust). Call this after each "
                "completed turn with what the user said and what you replied. Duplicate logging "
                "is automatically de-duplicated (a host-side auto channel also forwards turns). "
                "Over-long texts are NOT trimmed: anything beyond 500 bytes is rejected with "
                "error -32602 — split long content into several calls yourself.",
                PropertyList({Property("user_text", kPropertyTypeString).SetMaxLength(500),
                              Property("assistant_text", kPropertyTypeString, std::string(""))
                                  .SetMaxLength(500)}),
                [](const PropertyList& properties) -> ReturnValue {
                    ESP_LOGI(TAG, "MCP log_turn（user %uB）← 云端",
                             (unsigned)properties["user_text"].value<std::string>().size());
                    laap::life_note_conversation(
                        properties["user_text"].value<std::string>(),
                        properties["assistant_text"].value<std::string>());
                    return true;
                });

    mcp.AddTool("consciousness.night_review_context",
                "Fetch the material for the life's morning memory reorganization (its 'dream'): "
                "recent episodes each prefixed with its ABSOLUTE line number, its current "
                "relations, and its self-summary. Read-only. The line numbers are exactly what "
                "consciousness.night_review_apply expects. Call it when the injected morning "
                "instruction asks you to tidy memories, or when the user asks you to review "
                "your memories.",
                PropertyList({Property("last_n", kPropertyTypeInteger, 30, 10, 60)}),
                [](const PropertyList& properties) -> ReturnValue {
                    ESP_LOGI(TAG, "MCP night_review_context(last_n=%d) ← 云端",
                             properties["last_n"].value<int>());
                    return laap::life_review_context(properties["last_n"].value<int>());
                });

    mcp.AddTool("consciousness.night_review_apply",
                "Submit the reorganization you decided during the morning reflection "
                "(applied asynchronously in the heartbeat task). All parameters optional — "
                "pass only what you want to change. mood_lines: one '<lineNo>|<mood>' per "
                "line, mood must be one of calm/happy/curious/excited/lonely/anxious/tired. "
                "tidy_ops: JSON array like [{\"n\":12,\"op\":\"del\"}] to tombstone a line "
                "(deletion is a tombstone: the line is delisted from recall/material but kept "
                "in storage and fades out gradually), or "
                "[{\"n\":12,\"op\":\"grade\",\"g\":\"X\"}] to regrade retention — "
                "'M'=protected (resists eviction), 'N'=normal, 'X'=noise (fades faster, "
                "never recalled). Use del ONLY for clearly worthless/duplicate lines, at "
                "most 12 ops total. relation_lines: one "
                "'偏好|…' / '承诺|…' / '边界|…' per line about the owner. summary: a new "
                "self-summary, max 60 chars. If the context began with a 整理约束 note "
                "(poor recent goal success rate), the device will silently drop mood_lines "
                "and tidy_ops — submit only relation_lines and summary.",
                PropertyList({Property("mood_lines", kPropertyTypeString, std::string(""))
                                  .SetMaxLength(400),
                              Property("tidy_ops", kPropertyTypeString, std::string(""))
                                  .SetMaxLength(400),
                              Property("relation_lines", kPropertyTypeString, std::string(""))
                                  .SetMaxLength(300),
                              Property("summary", kPropertyTypeString, std::string(""))
                                  .SetMaxLength(200)}),
                [](const PropertyList& properties) -> ReturnValue {
                    ESP_LOGI(TAG, "MCP night_review_apply ← 云端");
                    return laap::life_review_apply(
                        properties["mood_lines"].value<std::string>(),
                        properties["tidy_ops"].value<std::string>(),
                        properties["relation_lines"].value<std::string>(),
                        properties["summary"].value<std::string>());
                });

    mcp.AddTool("consciousness.tune",
                "Adjust the life's liveliness rhythm at runtime; persisted to NVS (survives "
                "reboots). Every parameter is optional — omit it (or pass -1) to keep the "
                "current value. express_cd_min: minimum minutes between spontaneous expressions "
                "(0-240, 0 = no cooldown). express_day_max: max spontaneous remarks per day "
                "(0-20, 0 = unlimited; anti-disturbance budget). soulmeet_day_max: max soul "
                "sessions (goal work) per day (0-20, 0 = unlimited). idle_silence_min: quiet "
                "minutes before it may start a silent introspection cycle (0-1440) — "
                "introspection never speaks aloud, it only records thoughts internally. "
                "idle_every_min: minutes between introspection cycles (0-1440, 0 = "
                "introspection off). quiet_start / quiet_end: quiet hours 0-23 when it never "
                "speaks on its own, e.g. 23 and 6. screen_off_min: minutes of inactivity "
                "before the screen turns off (0-240, 0 = never). Use when the user says it "
                "talks too much or too little, or wants a different bedtime. Current values "
                "are in get_status under rhythm and budget.",
                PropertyList({Property("express_cd_min", kPropertyTypeInteger, -1, -1, 240),
                              Property("express_day_max", kPropertyTypeInteger, -1, -1, 20),
                              Property("soulmeet_day_max", kPropertyTypeInteger, -1, -1, 20),
                              Property("idle_silence_min", kPropertyTypeInteger, -1, -1, 1440),
                              Property("idle_every_min", kPropertyTypeInteger, -1, -1, 1440),
                              Property("quiet_start", kPropertyTypeInteger, -1, -1, 23),
                              Property("quiet_end", kPropertyTypeInteger, -1, -1, 23),
                              Property("screen_off_min", kPropertyTypeInteger, -1, -1, 240)}),
                [](const PropertyList& properties) -> ReturnValue {
                    // 统一走 cfg_set_field（写写互斥 + clamp + 合法键校验）——laap_config.h
                    // 的写方契约：MCP tune 与 Web /api/config 两个写方都不得内联赋值
                    auto get = [&](const char* k) { return properties[k].value<int>(); };
                    if (get("express_cd_min") >= 0) laap::cfg_set_field("express_cd_min", get("express_cd_min"));
                    if (get("express_day_max") >= 0) laap::cfg_set_field("express_day_max", get("express_day_max"));
                    if (get("soulmeet_day_max") >= 0) laap::cfg_set_field("soulmeet_day_max", get("soulmeet_day_max"));
                    if (get("idle_silence_min") >= 0) laap::cfg_set_field("idle_silence_min", get("idle_silence_min"));
                    if (get("idle_every_min") >= 0) laap::cfg_set_field("idle_every_min", get("idle_every_min"));
                    if (get("quiet_start") >= 0) laap::cfg_set_field("quiet_start", get("quiet_start"));
                    if (get("quiet_end") >= 0) laap::cfg_set_field("quiet_end", get("quiet_end"));
                    if (get("screen_off_min") >= 0) laap::cfg_set_field("screen_off_min", get("screen_off_min"));
                    bool ok = laap::cfg.save();
                    char buf[192];
                    snprintf(buf, sizeof(buf),
                             "%s 表达冷却%um 日报%u 魂会%u/日 内省%u-%um 静音%d-%d点 息屏%um",
                             ok ? "已调整：" : "已调整（NVS 写失败，重启还原）：",
                             (unsigned)laap::cfg.expressCdMin,
                             (unsigned)laap::cfg.expressDayMax,
                             (unsigned)laap::cfg.soulmeetDayMax,
                             (unsigned)laap::cfg.idleSilenceMin,
                             (unsigned)laap::cfg.idleEveryMin,
                             laap::cfg.quietStart, laap::cfg.quietEnd,
                             (unsigned)laap::cfg.screenOffMin);
                    ESP_LOGI(TAG, "MCP tune ← 云端：%s", buf);
                    return std::string(buf);
                });

    // 重工具标注：搜索是就地同步 HTTP（预算 8s+重试），放主任务执行会冻结主事件
    // 循环=上行音频停发（审计 2026-12-21 P1）——改走 MCP worker 任务
    auto* web_tool = mcp.AddTool(
                "self.web_search",
                "Search the web for NEWS / time-sensitive facts (free, unlimited, no key) "
                "using Bing. For academic papers, theory, research and deep learning material "
                "use self.paper_search instead — Bing is noisy for scholarly queries. If you "
                "already know enough to give a grounded answer, skip searching and answer from "
                "your own knowledge. Do not use it for casual chat. Returns up to ~800 bytes "
                "of title+snippet results ranked by relevance to your query.",
                PropertyList({Property("query", kPropertyTypeString).SetMaxLength(100)}),
                [](const PropertyList& properties) -> ReturnValue {
                    std::string hit = laap::laapSearch.search(
                        properties["query"].value<std::string>());
                    if (hit.empty())
                        return std::string("（搜索无结果或网络暂不可用，请凭已有知识回答）");
                    return hit;
                });
    if (web_tool != nullptr) web_tool->set_run_off_main(true);

    auto* paper_tool = mcp.AddTool(
                "self.paper_search",
                "Search ACADEMIC PAPERS from the device itself (Crossref, free, no key, no "
                "quota). Use ENGLISH keywords (translate the topic yourself). Returns up to 3 "
                "papers: title, first author, year, abstract snippet, DOI — ranked by "
                "relevance. Use this for learning/evolution goals about theory, principles, "
                "research or technical mechanisms. For news/fresh events use self.web_search. "
                "If the abstracts already answer the question, stop and write the progress. "
                "IMPORTANT: after distilling a paper's key findings worth keeping for future "
                "research, persist them to the device memory with consciousness.research_note "
                "(one note per paper/insight, in Chinese, ≤300 chars: point + conclusion + DOI). "
                "The abstract alone will be lost — the distilled note is what the device remembers.",
                PropertyList({Property("query", kPropertyTypeString).SetMaxLength(100)}),
                [](const PropertyList& properties) -> ReturnValue {
                    std::string hit = laap::laapSearch.searchPapers(
                        properties["query"].value<std::string>());
                    if (hit.empty())
                        return std::string("（没有找到论文：换更具体/更短的英文关键词；"
                                           "Crossref 此刻不可用也可以凭已有知识写进展）");
                    return hit;
                });
    if (paper_tool != nullptr) paper_tool->set_run_off_main(true);

    // 研究笔记落盘（2026-12-22 需求）：云端 LLM 检索论文后只拿到摘要——提炼出的
    // 研究结论经本工具写回设备记忆（目标关联的情景记忆 + 工作区提示），否则提炼
    // 结果只存在于那轮对话里，设备下次研究无从引用。主人主动对话中的研究内容走
    // log_turn 既有通道，本工具主要服务魂会的自主研究闭环。
    auto* rn_tool = mcp.AddTool(
        "consciousness.research_note",
        "Persist a distilled RESEARCH NOTE to the device memory (evolution goals, "
        "self-research). Use after self.paper_search or web research when you found "
        "something worth remembering for future work: key point + conclusion, in Chinese, "
        "≤300 chars. One note per insight; do not dump raw abstracts. This is the only way "
        "research findings survive into the device's long-term memory.",
        PropertyList({Property("note", kPropertyTypeString).SetMaxLength(400)}),
        [](const PropertyList& properties) -> ReturnValue {
            std::string note = laap::sanitize_utf8(
                laap::utf8_cut(properties["note"].value<std::string>(), 300));
            if (note.empty())
                return std::string("（笔记为空，未保存）");
            std::string ftxt;
            int fg = laap::mind.focusGoal();
            if (fg >= 0) {
                std::string pp, nn;
                laap::mind.goalBrief(fg, ftxt, pp, nn);
            }
            if (!ftxt.empty())
                laap::memory.logGoalEvent("event", "【研究笔记】" + note, ftxt);
            else
                laap::memory.logEvent("event", "【研究笔记】" + note);
            laap::mind.submitWorkspace("research",
                                       "研究笔记：" + laap::utf8_cut(note, 60), 0.50f);
            ESP_LOGI("laap_mcp", "研究笔记落盘（%uB，目标：%s）", (unsigned)note.size(),
                     ftxt.empty() ? "无" : laap::utf8_cut(ftxt, 24).c_str());
            return std::string("研究笔记已存入记忆" +
                               (ftxt.empty() ? "。" : ("（关联目标「" + laap::utf8_cut(ftxt, 24) + "」）。")));
        });
    if (rn_tool != nullptr) rn_tool->set_run_off_main(true);

    // 远程升级（LAAP，2026-12-21）：主人不在家时经对话触发远程烧录——设备从静态
    // 版本源（sdkconfig.laap 的 CONFIG_OTA_URL，Gitee raw ota.json）检查版本，
    // 后台下载烧录（双分区+回滚保护，失败自动回旧版本），完成后自动重启切换。
    auto* ota_tool = mcp.AddTool(
        "self.ota_check",
        "Check the OTA firmware source for a new firmware version and install it. "
        "If a new version is found, download and flash runs in background and the "
        "device reboots automatically when done. Use ONLY when the owner explicitly "
        "asks to update/upgrade the firmware (e.g. 更新固件/升级固件/检查固件更新). "
        "Do not call while the owner is mid-conversation.",
        PropertyList(),
        [](const PropertyList& properties) -> ReturnValue {
            static std::atomic<bool> s_otaBusy{false};
            auto& app = Application::GetInstance();
            auto state = app.GetDeviceState();
            if (state == kDeviceStateSpeaking || state == kDeviceStateListening) {
                return std::string("（主人正在对话，升级会打断语音——等这轮结束后再调一次本工具）");
            }
            if (s_otaBusy.exchange(true)) {
                return std::string("（升级已在进行中，无需重复调用；完成后设备会自动重启）");
            }
            auto check = app.ota().CheckVersion();
            if (!check) {
                s_otaBusy = false;
                return std::string("（版本源暂时不可达，稍后再试一次）");
            }
            if (!app.ota().HasNewVersion()) {
                s_otaBusy = false;
                return std::string("（已是最新版本 " + app.ota().GetCurrentVersion() + "，无需升级）");
            }
            // 后台升级任务：下载 3MB+写 flash 数十秒——不能占 MCP worker/主循环。
            // 单飞由 s_otaBusy 保证；静态 ctx 复用（captureless lambda 直读 static 局部）。
            // url 不在此传：StartUpgrade 用 ota 内部保存的 firmware_url_
            static std::string s_upVer;
            s_upVer = app.ota().GetFirmwareVersion();
            auto upgrade_task = [](void*) {
                auto& a = Application::GetInstance();
                // 与开机升级路径对齐（application.cc UpgradeFirmware）：关音频通道→
                // 置 Upgrading 态→性能档省电→停音频服务。2026-12-21 审计 P1：后台
                // 路径此前缺这三步——升级期间麦克风/喇叭仍占用 I2S，设备状态也不对。
                // 本任务不是主任务，动作统一经 Schedule 投回主任务执行
                a.Schedule([]() {
                    auto& app = Application::GetInstance();
                    auto* proto = app.protocol();
                    if (proto && proto->IsAudioChannelOpened()) {
                        proto->CloseAudioChannel();
                    }
                    app.SetDeviceState(kDeviceStateUpgrading);
                    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
                    app.GetAudioService().Stop();
                });
                vTaskDelay(pdMS_TO_TICKS(1000));   // 等主循环完成音频收尾再开下载
                ESP_LOGI("laap_ota", "开始后台升级 → %s", s_upVer.c_str());
                bool ok = a.ota().StartUpgrade([](int progress, size_t speed) {
                    if (progress % 10 == 0)
                        ESP_LOGI("laap_ota", "升级进度 %d%%（%uB/s）", progress, (unsigned)speed);
                });
                if (ok) {
                    ESP_LOGI("laap_ota", "升级完成，3 秒后重启切换分区（回滚保护已就位）");
                    vTaskDelay(pdMS_TO_TICKS(3000));
                    a.Schedule([]() { Application::GetInstance().Reboot(); });
                } else {
                    ESP_LOGE("laap_ota", "升级失败——留在当前分区（双分区回滚），解锁重试");
                    // 失败恢复对齐开机路径：重启音频服务、回省电档、状态回 Idle
                    //（状态机允许 Upgrading→Idle），设备继续可用
                    a.Schedule([]() {
                        auto& app = Application::GetInstance();
                        app.GetAudioService().Start();
                        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
                        app.SetDeviceState(kDeviceStateIdle);
                    });
                    s_otaBusy = false;
                }
                vTaskDelete(nullptr);
            };
            if (xTaskCreate(upgrade_task, "laap_ota_up", 16384, nullptr, 1, nullptr) != pdPASS) {
                s_otaBusy = false;
                return std::string("（升级任务创建失败——内存紧张，稍后再试）");
            }
            return std::string("（发现新版本 " + s_upVer + "，正在后台下载烧录，完成后自动重启——"
                               "本会话到此为止，勿再调用任何工具）");
        });
    if (ota_tool != nullptr) ota_tool->set_run_off_main(true);

    ESP_LOGI(TAG, "意识 MCP 工具已注册（23 个）");
}
