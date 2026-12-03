// SPDX-License-Identifier: GPL-3.0-only
// Platform task join bound.
//
// rt_task_stop() must never block indefinitely. On Linux a deferred cancel
// only runs at a cancellation point, so a task that spins without one can
// outlive the cancel request. The join therefore has its own deadline and
// reports failure instead of hanging. This probe starts exactly such a task
// and checks that the call returns within the compiled bound.
//
// The probe is built with a short RT_TASK_JOIN_MS so the gate stays cheap; the
// shipped board backend deletes the task and returns success immediately.

#include <stdbool.h>
#include <stdio.h>

#include "platform/rt_platform.h"

#ifndef RT_TASK_JOIN_MS_TEST
#define RT_TASK_JOIN_MS_TEST 200
#endif

static volatile bool g_spin;

static void spin_task(void *arg)
{
    (void)arg;
    while (g_spin) {
    }
}

static volatile bool g_park_quit;

static void park_task(void *arg)
{
    (void)arg;
    while (!g_park_quit) {
        rt_task_wait_ms(10);
    }
}

static int g_checks;
static int g_fails;

static void check(bool ok, const char *name)
{
    g_checks++;
    if (!ok) {
        g_fails++;
    }
    printf("%s  %s\n", ok ? "PASS" : "FAIL", name);
}

int main(void)
{
    // A task with no cancellation point: the cancel request is pending, the
    // join deadline must expire, and the call must report failure.
    void *handle = NULL;
    g_spin = true;
    check(rt_task_start(spin_task, NULL, "spin", 0, 0, 0, &handle) == 0,
          "start a task without a cancellation point");
    int64_t began = rt_now_us();
    int rc = rt_task_stop(handle);
    int64_t elapsed_us = rt_now_us() - began;
    check(rc != 0, "join reports failure instead of blocking forever");
    check(elapsed_us >= (int64_t)(RT_TASK_JOIN_MS_TEST - 20) * 1000,
          "join waited for its deadline");
    check(elapsed_us < (int64_t)(RT_TASK_JOIN_MS_TEST + 1500) * 1000,
          "join deadline is bounded");

    // Release the task and join again. The handle was deliberately retained
    // on failure, so the same handle can be used once the task can exit.
    g_spin = false;
    check(rt_task_stop(handle) == 0, "a later join reclaims the task");

    // A task that parks on the notification wait is a cancellation point, so
    // the normal path joins promptly and returns success.
    g_park_quit = false;
    handle = NULL;
    check(rt_task_start(park_task, NULL, "park", 0, 0, 0, &handle) == 0,
          "start a parked task");
    began = rt_now_us();
    rc = rt_task_stop(handle);
    elapsed_us = rt_now_us() - began;
    check(rc == 0, "parked task joins successfully");
    check(elapsed_us < (int64_t)RT_TASK_JOIN_MS_TEST * 1000,
          "parked task joins before the deadline");

    printf("task checks=%d fails=%d\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
