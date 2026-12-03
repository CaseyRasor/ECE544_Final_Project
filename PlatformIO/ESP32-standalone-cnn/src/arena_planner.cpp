#include "arena_planner.h"

#include <algorithm>

namespace {

constexpr int kAlign = 16;

int align_up(int v) { return (v + kAlign - 1) & ~(kAlign - 1); }

}  // namespace

TfLiteStatus ArenaPlanner::Init(unsigned char*, int) {
  n_ = 0;
  planned_ = false;
  overflow_ = false;
  peak_ = 0;
  return kTfLiteOk;
}

TfLiteStatus ArenaPlanner::AddBuffer(int size, int first_time_used, int last_time_used) {
  if (n_ >= kMax) {
    overflow_ = true;
    return kTfLiteError;
  }
  buf_[n_++] = {size, first_time_used, last_time_used, 0};
  planned_ = false;
  return kTfLiteOk;
}

// Place the buffers in the given order, each at the lowest offset where it
// overlaps no already-placed buffer that is alive at the same time.  Returns
// the peak (end of the highest buffer).
int ArenaPlanner::place(const int* order, int* offsets) const {
  int peak = 0;
  int placed[kMax];
  int np = 0;
  for (int k = 0; k < n_; ++k) {
    const Buf& b = buf_[order[k]];
    // Candidate offsets: 0 and the end of every placed buffer alive at the
    // same time, lowest first.
    int cand[kMax + 1];
    int nc = 0;
    cand[nc++] = 0;
    for (int j = 0; j < np; ++j) {
      const Buf& o = buf_[placed[j]];
      if (o.last < b.first || b.last < o.first) continue;
      cand[nc++] = align_up(offsets[placed[j]] + o.size);
    }
    std::sort(cand, cand + nc);
    int at = 0;
    for (int c = 0; c < nc; ++c) {
      bool fits = true;
      for (int j = 0; j < np && fits; ++j) {
        const Buf& o = buf_[placed[j]];
        if (o.last < b.first || b.last < o.first) continue;
        const int lo = offsets[placed[j]];
        fits = cand[c] + b.size <= lo || lo + o.size <= cand[c];
      }
      if (fits) {
        at = cand[c];
        break;
      }
    }
    offsets[order[k]] = at;
    placed[np++] = order[k];
    peak = std::max(peak, at + b.size);
  }
  return peak;
}

void ArenaPlanner::plan() {
  if (planned_) return;
  planned_ = true;
  if (n_ == 0) {
    peak_ = 0;
    return;
  }
  int order[kMax], offsets[kMax], best[kMax];
  int best_peak = -1;
  auto lifetime = [&](int i) { return buf_[i].last - buf_[i].first + 1; };
  for (int strategy = 0; strategy < 5; ++strategy) {
    for (int i = 0; i < n_; ++i) order[i] = i;
    std::stable_sort(order, order + n_, [&](int a, int b) {
      const Buf& x = buf_[a];
      const Buf& y = buf_[b];
      switch (strategy) {
        case 0:  // largest first, earlier first on a tie
          return x.size != y.size ? x.size > y.size : x.first < y.first;
        case 1:  // largest first, later first on a tie
          return x.size != y.size ? x.size > y.size : x.first > y.first;
        case 2:  // largest area (size x lifetime) first
          return int64_t(x.size) * lifetime(a) > int64_t(y.size) * lifetime(b);
        case 3:  // longest-lived first, then largest
          return lifetime(a) != lifetime(b) ? lifetime(a) > lifetime(b) : x.size > y.size;
        default:  // in execution order, largest first within a step
          return x.first != y.first ? x.first < y.first : x.size > y.size;
      }
    });
    const int peak = place(order, offsets);
    if (best_peak < 0 || peak < best_peak) {
      best_peak = peak;
      std::copy(offsets, offsets + n_, best);
    }
  }
  for (int i = 0; i < n_; ++i) buf_[i].offset = best[i];
  peak_ = size_t(best_peak);
}

size_t ArenaPlanner::GetMaximumMemorySize() {
  plan();
  return peak_;
}

TfLiteStatus ArenaPlanner::GetOffsetForBuffer(int buffer_index, int* offset) {
  if (overflow_ || buffer_index < 0 || buffer_index >= n_) return kTfLiteError;
  plan();
  *offset = buf_[buffer_index].offset;
  return kTfLiteOk;
}
