#pragma once
// ============================================================
// Core War 式极简自复制沙盒（P2 远期玩具层）
//   64 格环形磁带 + 7 条指令；程序把整段基因组复制到相邻区域=一次"出生"，
//   复制时按 1/16 概率逐字节变异；不能复制的个体在步数预算内灭绝。
//   每个空闲心跳最多执行 48 条指令（≈µs 级），世代/出生/灭绝进状态快照。
//   这**不是**生命或意识证明，只是一个可观测的"变异-复制-选择"开放式玩具。
// ============================================================
#include <cstdint>
#include <string>

namespace laap {

class Organism {
 public:
  void begin(uint32_t seed);
  void tick(uint32_t budget);   // 空闲心跳调用；budget=本次最多执行的指令数
  std::string line() const;     // 快照摘要（短）
  uint32_t generation() const { return gen_; }

 private:
  enum : uint8_t {
    O_NOP = 0, O_CPY = 1, O_INCR = 2, O_INCW = 3,
    O_JMP = 4, O_HALT = 5, O_MUT = 6,
  };
  static const int TAPE = 64;
  static const int GENOME = 10;    // 基因组=可进化程序（0..9 格，从 pc=0 开始被执行）
  static const int COPY_AT = GENOME;   // 固定复制器（10 组 cpy/incr/incw，生理结构不进化）
  static const int DEST = 44;      // 子代写入区（复制器+HALT 之后，无重叠）
  uint8_t tape_[TAPE];
  uint8_t best_[GENOME];        // 最近一次成功复制的基因组（灭绝后从这里再变异）
  uint8_t pc_ = 0, rp_ = 0, wp_ = 0;
  uint32_t gen_ = 0, births_ = 0, extinct_ = 0, steps_ = 0, seed_ = 1;
  bool halted_ = false;
  void reset(bool mutate);
  void seedClassic();
  bool replicated() const;
  uint8_t rnd();
};

extern Organism organism;

}  // namespace laap
