//===-- test_loop_bounds.cc - Test non-canonical loop bounds ----*- C++ -*-===//
//
// Part of the LOMP project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Clang always passes loops to the runtime with a lower bound of zero, an
/// increment of one, and a non-zero chunk size.  Other compilers (e.g. Flang)
/// do not, so here we call the runtime entry points directly with such loops,
/// and check that each iteration is executed exactly once.
///
//===----------------------------------------------------------------------===//

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <algorithm>
#include <atomic>
#include <limits>
#include <vector>
#include <omp.h>

extern "C" {
#define declareEntryPoints(width, type)                                        \
  void __kmpc_for_static_init_##width(void *, int32_t, int32_t, int32_t *,     \
                                      type *, type *, type *, type, type);     \
  void __kmpc_dispatch_init_##width(void *, int32_t, int32_t, type, type,      \
                                    type, type);                               \
  int32_t __kmpc_dispatch_next_##width(void *, int32_t, int32_t *, type *,     \
                                       type *, type *);
declareEntryPoints(4, int32_t)
declareEntryPoints(4u, uint32_t)
}

// Overloads so that the test itself can be a template.
#define wrapEntryPoints(width, type)                                           \
  static void staticInit(int32_t sched, int32_t * last, type * lb, type * ub,  \
                         type * st, type incr, type chunk) {                   \
    __kmpc_for_static_init_##width(nullptr, 0, sched, last, lb, ub, st, incr,  \
                                   chunk);                                     \
  }                                                                            \
  static void dispatchInit(int32_t sched, type lb, type ub, type incr,         \
                           type chunk) {                                       \
    __kmpc_dispatch_init_##width(nullptr, 0, sched, lb, ub, incr, chunk);      \
  }                                                                            \
  static bool dispatchNext(int32_t * last, type * lb, type * ub, type * st) {  \
    return __kmpc_dispatch_next_##width(nullptr, 0, last, lb, ub, st);         \
  }
wrapEntryPoints(4, int32_t)
wrapEntryPoints(4u, uint32_t)

enum { Offset = 64, Size = 4096 };
enum { schedStatic = 34 };

// All the loops have inclusive bounds.
static struct {
  int lb;
  int ub;
  int incr;
} loops[] = {
    {0, 99, 1},    {1, 1000, 1}, {1, 3, 1},    {5, 1000, 3},
    {100, 1, -1},  {999, 2, -4}, {7, 7, 1},    {1, 0, 1},
    {10, 1, 3},    {1, 10, -3},
    // The end of the last chunk is not representable if it is not clamped.
    {INT32_MAX - 2, INT32_MAX - 2, 1},
    {INT32_MAX - 100, INT32_MAX, 3},
    {INT32_MIN + 100, INT32_MIN, -1},
};

static struct {
  char const * name;
  int32_t schedule;
} dynamicSchedules[] = {
    {"static_chunked", 33},
    {"static", schedStatic},
    {"dynamic", 35},
    {"guided", 36},
    {"nonmonotonic:dynamic", 35 | (1 << 30)},
};

static std::vector<std::atomic<int>> executed(Size);
static std::atomic<int> outOfRange;

// Execute a chunk of the loop; first is the smallest value in the whole loop.
static void execute(int64_t lb, int64_t ub, int64_t incr, int64_t first) {
  for (auto i = lb; incr > 0 ? i <= ub : i >= ub; i += incr) {
    auto idx = i - first + Offset;
    if (idx < 0 || idx >= Size) {
      outOfRange++;
      return;
    }
    executed[idx]++;
  }
}

static bool check(char const * type, char const * name, int lb, int ub,
                  int incr, int chunk, int lastCount) {
  int failures = outOfRange;
  bool empty = incr > 0 ? lb > ub : lb < ub;

  for (int64_t i = lb; incr > 0 ? i <= ub : i >= ub; i += incr) {
    executed[i - std::min(lb, ub) + Offset]--;
  }
  for (auto & e : executed) {
    failures += e != 0;
    e = 0;
  }
  outOfRange = 0;
  failures += lastCount != (empty ? 0 : 1);
  if (failures) {
    printf("%s %s: lb %d, ub %d, incr %d, chunk %d: %d errors, %d threads had "
           "the last iteration ***FAILED***\n",
           type, name, lb, ub, incr, chunk, failures, lastCount);
  }
  return failures != 0;
}

template <typename T>
static int testType(char const * type) {
  int failures = 0;

  for (auto & l : loops) {
    bool empty = l.incr > 0 ? l.lb > l.ub : l.lb < l.ub;
    int first = std::min(l.lb, l.ub);

    for (int chunk : {0, 1, 7}) {
      // Chunks are only meaningful here for the dispatch interface.
      if (chunk != 7) {
        std::atomic<int> lastCount(0);
#pragma omp parallel
        {
          T lb = l.lb, ub = l.ub, st = 0;
          int32_t last = 0;
          staticInit(schedStatic, &last, &lb, &ub, &st, T(l.incr), T(chunk));
          // For an empty loop the bounds are left alone.
          execute(int32_t(lb), int32_t(ub), l.incr, first);
          lastCount += last != 0;
        }
        failures += check(type, "static_init", l.lb, l.ub, l.incr, chunk,
                          lastCount);
      }

      for (auto & s : dynamicSchedules) {
        // LOMP only uses static without a chunk size.
        if (s.schedule == schedStatic && chunk == 7) {
          continue;
        }
        std::atomic<int> lastCount(0);
#pragma omp parallel
        {
          T lb, ub, st;
          int32_t last = 0;
          bool sawLast = false;
          // Use the type of the loop to call the matching entry point.
          dispatchInit(s.schedule, T(l.lb), T(l.ub), T(l.incr), T(chunk));
          while (dispatchNext(&last, &lb, &ub, &st)) {
            execute(int32_t(lb), int32_t(ub), l.incr, first);
            sawLast = sawLast || last;
          }
          lastCount += sawLast && !empty;
        }
        failures +=
            check(type, s.name, l.lb, l.ub, l.incr, chunk, lastCount);
      }
    }
  }
  return failures;
}

// Test loops over (almost) the full range of the type. These have too many
// iterations to execute them, so only count how many we were given.
template <typename T>
static int testLargeLoop(char const * type) {
  T const lb = std::numeric_limits<T>::min();
  T const ub = std::numeric_limits<T>::max() - 2;
  int64_t const expected = int64_t(ub) - int64_t(lb) + 1;
  int failures = 0;

  for (auto & s : dynamicSchedules) {
    T chunk = s.schedule == schedStatic ? 0 : T(1) << 30;
    std::atomic<int64_t> iterations(0);
#pragma omp parallel
    {
      T myLb, myUb, st;
      int32_t last = 0;
      dispatchInit(s.schedule, lb, ub, T(1), chunk);
      while (dispatchNext(&last, &myLb, &myUb, &st)) {
        iterations += int64_t(myUb) - int64_t(myLb) + 1;
      }
    }
    if (iterations != expected) {
      printf("%s %s: large loop: %lld iterations instead of %lld "
             "***FAILED***\n",
             type, s.name, (long long)iterations, (long long)expected);
      failures++;
    }
  }
  return failures;
}

int main(void) {
  int failures = testType<int32_t>("int32_t") + testType<uint32_t>("uint32_t");
  failures += testLargeLoop<int32_t>("int32_t");
  failures += testLargeLoop<uint32_t>("uint32_t");

  printf("%d failures\n***%s***\n", failures, failures ? "FAILED" : "PASSED");
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
