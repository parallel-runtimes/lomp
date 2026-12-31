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
#include <atomic>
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

// Execute a chunk of the loop.
static void execute(int64_t lb, int64_t ub, int64_t incr) {
  for (auto i = lb; incr > 0 ? i <= ub : i >= ub; i += incr) {
    if (i + Offset < 0 || i + Offset >= Size) {
      outOfRange++;
      return;
    }
    executed[i + Offset]++;
  }
}

static bool check(char const * type, char const * name, int lb, int ub,
                  int incr, int chunk, int lastCount) {
  int failures = outOfRange;
  bool empty = incr > 0 ? lb > ub : lb < ub;

  for (int i = lb; incr > 0 ? i <= ub : i >= ub; i += incr) {
    executed[i + Offset]--;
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

    for (int chunk : {0, 1, 7}) {
      // Chunks are only meaningful here for the dispatch interface.
      if (chunk != 7) {
        std::atomic<int> lastCount(0);
#pragma omp parallel
        {
          T lb = l.lb, ub = l.ub, st = 0;
          int32_t last = 0;
          staticInit(schedStatic, &last, &lb, &ub, &st, l.incr, chunk);
          // For an empty loop the bounds are left alone.
          execute(int32_t(lb), int32_t(ub), l.incr);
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
          dispatchInit(s.schedule, l.lb, l.ub, l.incr, chunk);
          while (dispatchNext(&last, &lb, &ub, &st)) {
            execute(int32_t(lb), int32_t(ub), l.incr);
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

int main(void) {
  int failures = testType<int32_t>("int32_t") + testType<uint32_t>("uint32_t");

  printf("%d failures\n***%s***\n", failures, failures ? "FAILED" : "PASSED");
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
