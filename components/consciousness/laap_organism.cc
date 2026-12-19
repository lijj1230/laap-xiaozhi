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

// 经典复制子：15 条 CPY/INCR/INCW 循环把 tape[0..14] 抄到 tape[16..30]，
// 第 16 格 HALT 结束。抄完即"一个和自己一样的个体"存在于后半区。
void Organism::seedClassic() {
  memset(tape_, 0, sizeof(tape_));
  int p = 0;
  for (int k = 0; k < GENOME; k++) {   // 每条 cpy/incr/incw 抄 1 字节
    tape_[p++] = O_CPY;
    tape_[p++] = O_INCR;
    tape_[p++] = O_INCW;
  }
  // p==3*GENOME：程序区结束，HALT
  tape_[p] = O_HALT;
}

void Organism::begin(uint32_t seed) {
  seed_ = seed ? seed : 0x9E3779B9u;
  seedClassic();
  memcpy(best_, tape_, GENOME);
  reset(false);
}

// mutate=true：从最近成功基因组再随机变异 1~2 个字节（灭绝后的再探索）
void Organism::reset(bool mutate) {
  memset(tape_, 0, sizeof(tape_));
  memcpy(tape_, best_, GENOME);
  tape_[3 * GENOME] = O_HALT;
  if (mutate) {
    int n = 1 + (rnd() & 1);
    for (int i = 0; i < n; i++) tape_[rnd() % GENOME] = (uint8_t)(rnd() & 7);
  }
  pc_ = 0;
  rp_ = 0;
  wp_ = DEST;
  halted_ = false;
  steps_ = 0;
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
  }
  if (steps_ > 400) {      // 死循环/坏程序：预算内无法复制=灭绝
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
