// SPDX-License-Identifier: GPL-3.0-only
// One-shot allocation fault injection for the atomicity test. Host only.
//
// rt_fault_alloc_after(n) makes the nth subsequent rt_alloc/rt_alloc_aligned/
// rt_calloc call fail, then disarms. The rollback re-commit is therefore not
// affected by the same fault, which is exactly the situation a real
// out-of-memory failure creates.

static int fail_at = 0;
static int calls = 0;

void rt_fault_alloc_after(int n)
{
    fail_at = n;
    calls = 0;
}

int rt_fault_alloc_trip(void)
{
    if (fail_at <= 0) {
        return 0;
    }
    calls++;
    if (calls == fail_at) {
        fail_at = 0;
        return 1;
    }
    return 0;
}
