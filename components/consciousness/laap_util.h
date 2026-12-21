#pragma once
// ============================================================
// LAAP-lite 公共工具（移植自 laap-esp32 laap_llm/laap_memory 内的公共函数）
// ============================================================
#include <cstddef>
#include <string>
#include <vector>

namespace laap {

// 严格 UTF-8 清洗（GBK 伪 UTF-8 / 过长编码 / 非字符码点整类拒收——
// 毒字节会被大模型 API 整包 400，v3.67 语义 1:1）
std::string sanitize_utf8(const std::string& s);

// JSON 字符串转义（含 <0x20 → \uXXXX 控制字符缺口，v3.55 语义）
std::string json_escape(const std::string& s);

// 二字组覆盖率：小片段（提问/目标）的大二字组有多少出现在大文本中（0..1）
// —— 跑题检测与关系召回的相关性判定（v3.53 语义）
float bigram_coverage(const std::string& small, const std::string& big);
// 同上但大文本走裸缓冲（PSRAM 里的大文件免整块拷进内部堆；M6 内存优化）
float bigram_coverage(const std::string& small, const char* big, size_t bigLen);

// 二字组多数命中：small 的二字组 ≥30% 出现在 big 里（召回加分判据）
bool bigram_mostly_in(const std::string& small, const std::string& big);

// 字符串按 UTF-8"字符"切分的首字节偏移序列（多字节安全；词项切分/发散度用）
void collect_char_starts(const std::string& s, std::vector<size_t>& starts);

}  // namespace laap
