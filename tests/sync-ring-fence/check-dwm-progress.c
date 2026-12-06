/* SPDX-License-Identifier: MIT */
#include <windows.h>
#include <dwmapi.h>
#include <stdio.h>

int main(void)
{
    const ULONGLONG start = GetTickCount64();
    LARGE_INTEGER frequency;
    if (!QueryPerformanceFrequency(&frequency))
        return 1;

    puts("sample_qpc,qpc_frequency,complete_id,complete_qpc,displayed_id,displayed_qpc");
    do {
        DWM_TIMING_INFO timing = {.cbSize = sizeof(timing)};
        LARGE_INTEGER sample;
        HRESULT hr = DwmGetCompositionTimingInfo(NULL, &timing);
        if (FAILED(hr)) {
            fprintf(stderr, "DwmGetCompositionTimingInfo failed 0x%08lx\n", (unsigned long)hr);
            return 1;
        }
        QueryPerformanceCounter(&sample);
        printf("%lld,%lld,%llu,%llu,%llu,%llu\n", sample.QuadPart, frequency.QuadPart,
               timing.cFrameComplete, timing.qpcFrameComplete, timing.cFrameDisplayed, timing.qpcFrameDisplayed);
        Sleep(4);
    } while (GetTickCount64() - start < 5000);
    return 0;
}
