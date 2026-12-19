#include "laap_organism.h"
#include <esp_log.h>
#include <cstdio>
#include <cstring>

static const char* TAG = "laap_org";

namespace laap {

Organism organism;

// xorshift32：确定性、零依赖的变异源
uint8_t Organism::rnd() {
  seed_ ^= seed_ << 13;
  seed_ ^= seed_ >> 17;
  seed_ ^= seed_ << 5;
  return (uint8_t)(seed_ >> 8);
}

// 布局：[0..9]=基因组（数据，被复制，可变异） [10..39]=复制器（唯一被执行的代码，
// 生理结构不进化） [44..53]=子代区。pc 从复制器起点出发，避免随机基因组代码
// 挪动 rp/wp 指针导致复制必然失败（实测：随机基因组作代码跑，出生恒为 0）。
void Organism::seedClassic() {
  memset(tape_, 0, sizeof(tape_));
  for (int k = 0; k < GENOME; k++) {   // 复制器：每字节 3 条 cpy/rp++/wp++
    tape_[COPY_AT + 3 * k] = O_CPY;
    tape_[COPY_AT + 3 * k + 1] = O_INCR;
    tape_[COPY_AT + 3 * k + 2] = O_INCW;
  }
  tape_[COPY_AT + 3 * GENOME] = O_HALT;
}

void Organism::begin(uint32_t seed) {
  seed_ = seed ? seed : 0x9E3779B9u;
  seedClassic();
  // 初始基因组：全 NOP 也能被复制器照抄（复制成功=出生），变异注入多样性
  for (int i = 0; i < GENOME; i++) best_[i] = (uint8_t)(rnd() & 7);
  reset(false);
}

// mutate=true：从最近成功基因组再随机变异 1~2 个字节（灭绝后的再探索）
void Organism::reset(bool mutate) {
  memset(tape_, 0, sizeof(tape_));
  seedClassic();                 // 重建固定复制器（每次 reset 都要，防被坏程序覆盖）
  for (int i = 0; i < GENOME; i++) tape_[i] = best_[i];
  if (mutate) {
    int n = 1 + (rnd() & 1);
    for (int i = 0; i < n; i++) tape_[rnd() % GENOME] = (uint8_t)(rnd() & 7);
  }
  pc_ = COPY_AT;   // 只有复制器被执行；基因组是数据（被照抄），不是代码
  rp_ = 0;
  wp_ = DEST;
  halted_ = false;
  steps_ = 0;
  // 发育噪声 1/32：某条被复制的字节变异——灭绝因此偶有发生，
  // 否则复制器完美运转会让"灭绝"计数永远为 0（开放式玩具失去淘汰）
  if (mutate && (rnd() & 31) == 0) {
    uint8_t slot = rnd() % GENOME;
    tape_[rp_ + slot] = tape_[slot] ^ (uint8_t)(1 + (rnd() & 3));   // 写入端经 rp 缓冲
    wp_ = DEST + slot;
  }
}

// 整段基因组复制检测：子代区 DEST..DEST+GENOME-1 与 0..GENOME-1 逐字节相同
bool Organism::replicated() const {
  for (int i = 0; i < GENOME; i++)
    if (tape_[DEST + i] != tape_[i]) return false;
  return true;
}

void Organism::tick(uint32_t budget) {
  if (budget == 0) return;
  for (uint32_t i = 0; i < budget && !halted_; i++) {
    uint8_t op = tape_[pc_];
    steps_++;
    switch (op) {
      case O_CPY:
        tape_[wp_] = tape_[rp_];
        pc_ = (uint8_t)((pc_ + 1) & 63);
        break;
      case O_INCR:
        rp_ = (uint8_t)((rp_ + 1) & 63);
        pc_ = (uint8_t)((pc_ + 1) & 63);
        break;
      case O_INCW:
        wp_ = (uint8_t)((wp_ + 1) & 63);
        pc_ = (uint8_t)((pc_ + 1) & 63);
        break;
      case O_JMP:
        pc_ = (uint8_t)(tape_[(pc_ + 1) & 63] & 63);
        break;
      case O_HALT:
        halted_ = true;
        break;
      case O_MUT:
        tape_[wp_] = (uint8_t)((tape_[wp_] ^ 0x5A) & 7);
        pc_ = (uint8_t)((pc_ + 1) & 63);
        break;
      default:   // NOP / 非法操作码
        pc_ = (uint8_t)((pc_ + 1) & 63);
        break;
    }
  }
  if (halted_) {
    if (replicated()) {
      // 出生：子代区=已验证的完整基因组，留作基线；下一代从基线再变异
      memcpy(best_, tape_ + DEST, GENOME);
      gen_++;
      births_++;
      if (gen_ % 100 == 0)
        ESP_LOGI(TAG, "自复制沙盒：第%u代（出生%u 灭绝%u）",
                 (unsigned)gen_, (unsigned)births_, (unsigned)extinct_);
      reset(true);
    } else {
      extinct_++;          // halted 但没抄完=绝后
      reset(true);
    }
    return;
  }  if (steps_ > 400) {      // 死循环/坏程序：预算内无法复制=灭绝
    extinct_++;
    reset(true);
  }
}

std::string Organism::line() const {
  char b[96];
  snprintf(b, sizeof(b), "自复制沙盒 第%u代 出生%u 灭绝%u",
           (unsigned)gen_, (unsigned)births_, (unsigned)extinct_);
  return std::string(b);
}

}  // namespace laap
