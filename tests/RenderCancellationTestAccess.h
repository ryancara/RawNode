#pragma once

#include "RenderCancellation.h"

// Borrow only a test-owned epoch.
class RenderCancellationTestAccess {
 public:
  static RenderCancellation token(const std::atomic<int> &epoch, int expected) {
    return RenderCancellation(epoch, expected);
  }
};
