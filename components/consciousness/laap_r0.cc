#include "laap_r0.h"
#include "laap_fs.h"
#include <cmath>
#include <cstring>
#include <cstdint>
#include <esp_log.h>

static const char* TAG = "laap_r0";

namespace laap {

LaapR0 r0;

// 确定性 LCG（Arduino random 的固定种子语义等价物；esp_random 是真随机，
// 会让储备池不可复现，违背"固定种子行为可复现"的设计原则）
static uint32_t s_rng = 20260928UL;
static int32_t rng_range(int32_t lo, int32_t hi) {   // [lo, hi) 均匀整数
  s_rng = s_rng * 1664525UL + 1013904223UL;
  return lo + (int32_t)((s_rng >> 8) % (uint32_t)(hi - lo));
}

static float clamp01(float v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }

// ---- 学习进度持久化：magic+steps+roll+h+xPrev+pred+wOut，148B ----
static const uint32_t kR0Magic = 0x52304231UL;    // "R0B1"
static const char* R0_PATH = "/mem/r0.bin";

bool LaapR0::saveState() {
  if (!run_) return true;                         // 没跑过的全新状态无可存
  const size_t NF = N + NI + NI + NI * OUT;       // h(8)+xPrev(2)+pred(2)+wOut(22) = 34
  const size_t kHdr = 12;                         // magic(4)+steps(4)+roll(4)
  uint8_t buf[kHdr + NF * 4];
  size_t o = 0;
  memcpy(buf + o, &kR0Magic, 4); o += 4;
  uint32_t st = steps_; memcpy(buf + o, &st, 4); o += 4;
  float ro = roll_; memcpy(buf + o, &ro, 4); o += 4;
  for (int i = 0; i < N; i++) { float v = h_[i]; memcpy(buf + o, &v, 4); o += 4; }
  for (int i = 0; i < NI; i++) { float v = xPrev_[i]; memcpy(buf + o, &v, 4); o += 4; }
  for (int i = 0; i < NI; i++) { float v = pred_[i]; memcpy(buf + o, &v, 4); o += 4; }
  for (int i = 0; i < NI; i++)
    for (int j = 0; j < OUT; j++) { float v = wOut_[i][j]; memcpy(buf + o, &v, 4); o += 4; }
  return fs_write_buf(R0_PATH, (const char*)buf, o);
}

bool LaapR0::loadState() {
  size_t len = 0;
  const size_t NF = N + NI + NI + NI * OUT;
  const size_t kHdr = 12;                         // 与 saveState 的头部严格一致
  char* p = fs_read_alloc(R0_PATH, kHdr + NF * 4, len);
  if (p == nullptr || len != kHdr + NF * 4) { free(p); return false; }
  size_t o = 0;
  uint32_t magic; memcpy(&magic, p + o, 4); o += 4;
  if (magic != kR0Magic) { free(p); return false; }
  uint32_t st; memcpy(&st, p + o, 4); o += 4;
  float ro; memcpy(&ro, p + o, 4); o += 4;
  auto fin = [](float v) { return std::isfinite(v) && v > -1e3f && v < 1e3f; };
  if (!fin(ro)) { free(p); return false; }   // 审查 C-P3：roll 与状态字段同标准校验，
                                             // 毒值随 blob 持久化往返，接上消费者即毒源
  float h[N], xPrev[NI], pred[NI], wOut[NI][OUT];
  bool ok = true;
  for (int i = 0; i < N && ok; i++) { float v; memcpy(&v, p + o, 4); o += 4; if (!fin(v)) ok = false; h[i] = v; }
  for (int i = 0; i < NI && ok; i++) { float v; memcpy(&v, p + o, 4); o += 4; if (!fin(v)) ok = false; xPrev[i] = v; }
  for (int i = 0; i < NI && ok; i++) { float v; memcpy(&v, p + o, 4); o += 4; if (!fin(v)) ok = false; pred[i] = v; }
  for (int i = 0; i < NI && ok; i++)
    for (int j = 0; j < OUT && ok; j++) { float v; memcpy(&v, p + o, 4); o += 4; if (!fin(v)) ok = false; wOut[i][j] = v; }
  free(p);
  if (!ok) return false;                          // 半毒 blob 不落地：任一字段校验失败整包弃用
  for (int i = 0; i < N; i++) h_[i] = h[i];       // ESN 隐状态恢复（此前被并入上行行尾注释，重启后 h_ 恒零）
  for (int i = 0; i < NI; i++) { xPrev_[i] = xPrev[i]; pred_[i] = pred[i]; }
  for (int i = 0; i < NI; i++)
    for (int j = 0; j < OUT; j++) wOut_[i][j] = wOut[i][j];
  steps_ = st; roll_ = ro; run_ = true;
  ESP_LOGI(TAG, "R0 状态恢复：steps=%lu roll=%.3f", (unsigned long)steps_, (double)roll_);
  return true;
}

void LaapR0::begin() {
  s_rng = 20260928UL;                             // 固定种子：储备池确定，行为可复现
  for (int i = 0; i < N; i++) {
    for (int j = 0; j < N; j++)
      wRes_[i][j] = (i == j) ? 0.0f : (rng_range(-350, 350) / 1000.0f);
    for (int k = 0; k < NI; k++) wIn_[i][k] = rng_range(-500, 500) / 1000.0f;
  }
  for (int o = 0; o < NI; o++)
    for (int j = 0; j < OUT; j++) wOut_[o][j] = 0.0f;   // 读出层从零学起
  // 幂迭代估谱半径并归一化到 0.9——"回声态"从断言变成构造性保证（原版 v3.49 审计补）
  {
    float v[N];
    for (int i = 0; i < N; i++) v[i] = 1.0f;
    float rho = 0;
    for (int it = 0; it < 12; it++) {
      float w[N], n2 = 0;
      for (int i = 0; i < N; i++) {
        float s = 0;
        for (int j = 0; j < N; j++) s += wRes_[i][j] * v[j];
        w[i] = s; n2 += s * s;
      }
      n2 = sqrtf(n2);
      if (n2 < 1e-6f) break;
      rho = n2;
      for (int i = 0; i < N; i++) v[i] = w[i] / n2;
    }
    if (rho > 1e-6f) {
      float sc = 0.9f / rho;
      for (int i = 0; i < N; i++)
        for (int j = 0; j < N; j++) wRes_[i][j] *= sc;
    }
  }
  run_ = false; err_ = roll_ = 0; steps_ = 0;
}

void LaapR0::tick(float motion01, float rssi01) {
  float x[NI] = { clamp01(motion01), clamp01(rssi01) };
  if (!std::isfinite(x[0]) || !std::isfinite(x[1])) return;  // 异常输入不进状态（防 NaN 毒化权重）
  if (!run_) {                                    // 首拍：无预测可评，只建状态
    memcpy(xPrev_, x, sizeof(x));
    run_ = true;
    for (int i = 0; i < N; i++) {
      float s = 0;
      for (int k = 0; k < NI; k++) s += wIn_[i][k] * x[k];
      h_[i] = tanhf(s);
    }
    return;
  }
  // 1) 误差：上一拍的预测 vs 这一拍实际（两维都归一到 0..1）
  float e[NI] = { x[0] - pred_[0], x[1] - pred_[1] };
  err_ = sqrtf(e[0] * e[0] + e[1] * e[1]) * 0.7071f;
  roll_ = 0.98f * roll_ + 0.02f * err_;
  // 2) 读出层在线 LMS（线性自适应，无发散风险）
  float phi[OUT];
  for (int i = 0; i < N; i++) phi[i] = h_[i];
  phi[N] = xPrev_[0]; phi[N + 1] = xPrev_[1]; phi[N + 2] = 1.0f;
  for (int o = 0; o < NI; o++)
    for (int j = 0; j < OUT; j++) wOut_[o][j] += 0.04f * e[o] * phi[j];
  // 3) 更新储备池——唯一的循环计算：h(t) 依赖 h(t-1)
  for (int i = 0; i < N; i++) {
    float s = 0;
    for (int j = 0; j < N; j++) s += wRes_[i][j] * h_[j];
    for (int k = 0; k < NI; k++) s += wIn_[i][k] * x[k];
    h_[i] = 0.65f * h_[i] + 0.35f * tanhf(s);
  }
  // 4) 用新状态出下一拍预测
  for (int i = 0; i < N; i++) phi[i] = h_[i];
  phi[N] = x[0]; phi[N + 1] = x[1];               // phi[N+2] 恒为 1
  for (int o = 0; o < NI; o++) {
    float p = 0;
    for (int j = 0; j < OUT; j++) p += wOut_[o][j] * phi[j];
    pred_[o] = clamp01(p);
  }
  memcpy(xPrev_, x, sizeof(x));
  steps_++;
}

}  // namespace laap
