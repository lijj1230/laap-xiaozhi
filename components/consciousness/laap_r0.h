#pragma once
// ============================================================
//  R0 微型循环处理器（移植自 laap-esp32 laap_r0 v3.50，算法 1:1）：
//  8 单元回声状态网络（ESN）。本架构唯一"权重级"循环计算：
//  隐状态 h(t) 逐拍依赖 h(t-1)，在线学习预测下一拍的世界传感
//  （房间动静、WiFi 信号质量）。预测误差 = 对世界的惊讶度，
//  回注认知（noteSurprise → curiosity）。
//  储备池固定种子免训练；读出层在线 LMS 自适应，设备上自己学。
//  学习进度持久化 /mem/r0.bin（~148B 原子写；魔数/尺寸/isfinite 校验），
//  重启后"身体直觉"连续——惊讶只来自世界真变化（R3 语义不混入假新颖）。
//  （2026-12-21 审计：移植时本模块整体遗漏，noteSurprise 成死接口断供）
// ============================================================
#include <cstdint>

namespace laap {

class LaapR0 {
public:
  void begin();                                   // 固定种子生成储备池
  void tick(float motion01, float rssi01);        // 每拍：误差→学习→更新隐状态→出下一拍预测
  float lastErr() const { return err_; }          // 本拍归一化误差 0..1（惊讶度）
  float rollingErr() const { return roll_; }      // 滚动平均（长期惊讶水位）
  uint32_t steps() const { return steps_; }
  bool saveState();                               // /mem/r0.bin（原子写）
  bool loadState();                               // 开机恢复；校验失败=全新

private:
  static const int N = 8, NI = 2, OUT = N + NI + 1;
  float wRes_[N][N];                              // 固定随机储备池（谱半径<1，回声态）
  float wIn_[N][NI];                              // 固定输入权重
  float wOut_[NI][OUT];                           // 读出层（在线学）
  float h_[N] = {0};
  float pred_[NI] = {0};                          // 上拍算出的"对这一拍的预测"
  float xPrev_[NI] = {0};
  bool run_ = false;                              // 是否已有上一拍（首拍只建状态）
  float err_ = 0, roll_ = 0;
  uint32_t steps_ = 0;
};

extern LaapR0 r0;

}  // namespace laap
