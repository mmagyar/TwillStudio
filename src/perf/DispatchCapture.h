#pragma once
#include <vector>

namespace twill::perf {

struct DispatchCaptureBatch {
  std::vector<int> costs;
  std::vector<int> order;
  std::vector<int> mix;
};

class DispatchRecorder {
 public:
  void record(const int* costs, int count, const int* order, const int* mix, int mix_count) {
    DispatchCaptureBatch batch;
    batch.costs.assign(costs, costs + count);
    batch.order.assign(order, order + count);
    batch.mix.assign(mix, mix + mix_count);
    batches_.push_back(std::move(batch));
  }

  void clear() { batches_.clear(); }

  const std::vector<DispatchCaptureBatch>& batches() const { return batches_; }

 private:
  std::vector<DispatchCaptureBatch> batches_;
};

}
