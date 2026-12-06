/* SPDX-License-Identifier: MIT */
#ifndef TEARCHECK_PACED_FRAMES_H
#define TEARCHECK_PACED_FRAMES_H

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

struct paced_frames {
    HANDLE timer;
    unsigned hz, warmup, count, target, misses;
    BOOL capture_mode;
    LONGLONG frequency, start;
    ULONG64 cycles;
    LONGLONG *active;
};

static inline RECT
tearcheck_window_rect(void)
{
    RECT rect = { 100, 100, 1700, 1000 };
    char side[2];
    if (GetEnvironmentVariableA("VGPU_TEARCHECK_WINDOW_SIDE", side, sizeof(side)) == 1 &&
        (side[0] == 'L' || side[0] == 'R')) {
        RECT work;
        if (SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0)) {
            const LONG middle = work.left + (work.right - work.left) / 2;
            rect.left = (side[0] == 'L' ? work.left : middle) + 12;
            rect.right = (side[0] == 'L' ? middle : work.right) - 12;
            rect.top = work.top + 12;
            rect.bottom = work.top + (work.bottom - work.top) * 3 / 4;
        }
    }
    return rect;
}

static inline LONGLONG
paced_ticks(void)
{
    LARGE_INTEGER ticks;
    QueryPerformanceCounter(&ticks);
    return ticks.QuadPart;
}

static inline int
paced_frames_init(struct paced_frames *run, int seconds, int hz)
{
    if (!hz)
        return 1;
    const int max_hz = 600;
    const int max_seconds = run->capture_mode ? 120 : 15;
    if (hz < 30 || hz > max_hz || seconds < 2 || seconds > max_seconds) {
        printf("[FAIL] paced mode requires 2-%d seconds and 30-%d Hz\n", max_seconds, max_hz);
        return 0;
    }
    run->hz = (unsigned)hz;
    run->warmup = run->hz / 2;
    run->target = (unsigned)seconds * run->hz;
    run->active = (LONGLONG *)calloc(run->target, sizeof(*run->active));
    run->timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                       TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!run->active || !run->timer) {
        if (run->timer)
            CloseHandle(run->timer);
        free(run->active);
        puts("[FAIL] frame pacing setup");
        return 0;
    }
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    run->frequency = frequency.QuadPart;
    run->start = paced_ticks();
    return 1;
}

static inline int
paced_frames_step(struct paced_frames *run, unsigned frame, LONGLONG frame_start)
{
    if (!run->hz)
        return 1;
    const LONGLONG end = paced_ticks();
    const unsigned measured = frame > run->warmup ? frame - run->warmup : 0;
    const unsigned index = frame <= run->warmup ? frame : measured;
    const LONGLONG remaining = run->start + index * run->frequency / run->hz - end;
    if (measured) {
        run->active[run->count++] = end - frame_start;
        if (remaining <= 0)
            ++run->misses;
    }
    if (remaining > 0) {
        LARGE_INTEGER due;
        due.QuadPart = -(remaining * 10000000 / run->frequency) - 1;
        if (!SetWaitableTimer(run->timer, &due, 0, NULL, NULL, FALSE) ||
            WaitForSingleObject(run->timer, 1000) != WAIT_OBJECT_0)
            return 0;
    }
    if (frame == run->warmup) {
        run->start = paced_ticks();
        return QueryProcessCycleTime(GetCurrentProcess(), &run->cycles) != FALSE;
    }
    return 1;
}

static inline int
paced_compare_ticks(const void *left, const void *right)
{
    const LONGLONG a = *(const LONGLONG *)left;
    const LONGLONG b = *(const LONGLONG *)right;
    return a > b ? 1 : a < b ? -1 : 0;
}

static inline int
paced_frames_finish(struct paced_frames *run)
{
    if (!run->hz)
        return 1;
    ULONG64 end_cycles = 0;
    const LONGLONG end = paced_ticks();
    const int sampled = QueryProcessCycleTime(GetCurrentProcess(), &end_cycles);
    const int complete = sampled && run->count && run->count == run->target && end > run->start;
    if (complete) {
        qsort(run->active, run->count, sizeof(*run->active), paced_compare_ticks);
        const double us = 1000000.0 / run->frequency;
        printf("Paced frames: count=%u target_hz=%u fps=%.2f cycles_per_frame=%.0f missed=%u\n",
               run->count, run->hz, (double)run->count * run->frequency / (end - run->start),
               (double)(end_cycles - run->cycles) / run->count, run->misses);
        printf("Active frame time: p50=%.1f p90=%.1f p99=%.1f max=%.1f us\n",
               run->active[(run->count * 50 + 99) / 100 - 1] * us,
               run->active[(run->count * 90 + 99) / 100 - 1] * us,
               run->active[(run->count * 99 + 99) / 100 - 1] * us,
               run->active[run->count - 1] * us);
    } else {
        printf("[FAIL] paced run completed %u of %u measured frames\n", run->count, run->target);
    }
    CloseHandle(run->timer);
    free(run->active);
    return complete;
}

static inline int
paced_show_module(HMODULE module, const char *label)
{
    char path[MAX_PATH];
    const DWORD size = module ? GetModuleFileNameA(module, path, sizeof(path)) : 0;
    if (!size || size >= sizeof(path)) {
        printf("[FAIL] could not identify %s module\n", label);
        return 0;
    }
    printf("%s module: %s\n", label, path);
    return 1;
}

static inline int
paced_show_venus(void)
{
#ifdef _WIN64
    const wchar_t *name = L"vulkan_virtio.dll";
#else
    const wchar_t *name = L"vulkan_virtio32.dll";
#endif
    return paced_show_module(GetModuleHandleW(name), "Venus ICD");
}

#endif
