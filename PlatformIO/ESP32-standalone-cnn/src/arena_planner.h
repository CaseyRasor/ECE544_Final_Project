// Tensor-arena layout for TFLM: a drop-in MicroMemoryPlanner that tries a few
// greedy placement orders and keeps the one with the smallest peak.
//
// TFLM's GreedyMemoryPlanner places buffers largest first, but equal-sized
// buffers come out in an arbitrary order.  For this model that puts the
// second 32 KB activation above the first one and leaves the arena at 131 KB
// of activations where 97 KB is enough (the 32 KB input + 64 KB output of the
// fourth layer are the largest set alive at once).  The layout only changes
// addresses: every op sees the same data.
#pragma once
#include "tensorflow/lite/micro/memory_planner/micro_memory_planner.h"

class ArenaPlanner : public tflite::MicroMemoryPlanner {
 public:
  TfLiteStatus Init(unsigned char*, int) override;
  TfLiteStatus AddBuffer(int size, int first_time_used, int last_time_used) override;
  size_t GetMaximumMemorySize() override;
  int GetBufferCount() override { return n_; }
  TfLiteStatus GetOffsetForBuffer(int buffer_index, int* offset) override;
  bool preserves_all_tensors() const override { return false; }

 private:
  struct Buf {
    int size, first, last, offset;
  };
  static constexpr int kMax = 160;
  void plan();
  int place(const int* order, int* offsets) const;

  Buf buf_[kMax];
  int n_ = 0;
  bool planned_ = false;
  bool overflow_ = false;
  size_t peak_ = 0;
};
