#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <string.h>
#include "viogpum.h"

_Static_assert(sizeof(VIOGPU_ESCAPE) == 108, "VIOGPU escape ABI size");

static int read_ring_samples(PFND3DKMT_ESCAPE escape, D3DKMT_HANDLE adapter)
{
    puts("fence,context,ring,payload_size,frequency,submit_to_publish,publish_to_reply,last_irq_to_reply");
    for (UINT index = 0; index < VIOGPU_SYNC_RING_SAMPLE_COUNT; ++index) {
        VIOGPU_ESCAPE data = {
            .Type = VIOGPU_SYNC_RING_SAMPLE,
            .DataLength = sizeof(VIOGPU_SYNC_RING_SAMPLE_REQ),
            .SyncRingSample.Index = index,
        };
        D3DKMT_ESCAPE call = {
            .hAdapter = adapter,
            .Type = D3DKMT_ESCAPE_DRIVERPRIVATE,
            .pPrivateDriverData = &data,
            .PrivateDriverDataSize = sizeof(data),
        };
        const NTSTATUS status = escape(&call);
        if (status != 0) {
            fprintf(stderr, "VirtIO GPU SyncRingSample escape failed 0x%08lx\n", (unsigned long)status);
            return 1;
        }
        const VIOGPU_SYNC_RING_SAMPLE_REQ item = data.SyncRingSample;
        if (!item.QpcFrequency)
            break;
        printf("0x%llx,%lu,%lu,%lu,%llu,%llu,%llu,%llu\n",
               item.Fence, item.Context, item.Ring, item.PayloadSize, item.QpcFrequency,
               item.SubmitToPublish, item.PublishToReply, item.LastIrqToReply);
    }
    return 0;
}

int main(int argc, char **argv)
{
    const int samples = argc == 2 && strcmp(argv[1], "--ring-samples") == 0;
    if (argc != 1 && !samples)
        return 1;
    HMODULE gdi = LoadLibraryW(L"gdi32.dll");
    if (!gdi)
        return 1;
    PFND3DKMT_ENUMADAPTERS2 enumerate = (void *)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
    PFND3DKMT_QUERYADAPTERINFO query = (void *)GetProcAddress(gdi, "D3DKMTQueryAdapterInfo");
    PFND3DKMT_ESCAPE escape = (void *)GetProcAddress(gdi, "D3DKMTEscape");
    PFND3DKMT_CLOSEADAPTER close = (void *)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    if (!enumerate || !query || !escape || !close)
        return 1;

    D3DKMT_ADAPTERINFO adapters[16];
    D3DKMT_ENUMADAPTERS2 list = { .NumAdapters = ARRAYSIZE(adapters), .pAdapters = adapters };
    NTSTATUS status = enumerate(&list);
    if (status != 0) {
        fprintf(stderr, "D3DKMTEnumAdapters2 failed 0x%08lx\n", (unsigned long)status);
        return 1;
    }

    int result = 1;
    for (ULONG i = 0; i < list.NumAdapters; ++i) {
        VIOGPU_ADAPTERINFO info = {0};
        D3DKMT_QUERYADAPTERINFO request = {
            .hAdapter = adapters[i].hAdapter,
            .Type = KMTQAITYPE_UMDRIVERPRIVATE,
            .pPrivateDriverData = &info,
            .PrivateDriverDataSize = sizeof(info),
        };
        if (result && query(&request) == 0 && info.IamVioGPU == VIOGPU_IAM) {
            if (samples) {
                result = read_ring_samples(escape, request.hAdapter);
            } else {
                VIOGPU_ESCAPE data = { .Type = VIOGPU_SYNC_TIMING, .DataLength = sizeof(VIOGPU_SYNC_TIMING_REQ) };
                D3DKMT_ESCAPE call = {
                    .hAdapter = request.hAdapter,
                    .Type = D3DKMT_ESCAPE_DRIVERPRIVATE,
                    .pPrivateDriverData = &data,
                    .PrivateDriverDataSize = sizeof(data),
                };
                status = escape(&call);
                if (status == 0) {
                    VIOGPU_SYNC_TIMING_REQ timing = data.SyncTiming;
                    puts("frequency,ring_count,ring_ticks,slow_ring,ring_with_blt,slow_ring_without_blt,"
                         "blt_count,blt_ticks,slow_blt,blt_parked,ring_publish_ticks,ring_irq_samples,ring_irq_to_reply_ticks");
                    printf("%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
                           timing.QpcFrequency, timing.RingCount, timing.RingTicks, timing.SlowRingCount,
                           timing.RingWithBltCount, timing.SlowRingWithoutBltCount, timing.BltCount,
                           timing.BltTicks, timing.SlowBltCount, timing.BltParkedCount, timing.RingPublishTicks,
                           timing.RingIrqSamples, timing.RingIrqToReplyTicks);
                    result = 0;
                } else {
                    fprintf(stderr, "VirtIO GPU SyncTiming escape failed 0x%08lx\n", (unsigned long)status);
                }
            }
        }
        D3DKMT_CLOSEADAPTER adapter = { .hAdapter = adapters[i].hAdapter };
        status = close(&adapter);
        if (status != 0)
            fprintf(stderr, "D3DKMTCloseAdapter failed 0x%08lx\n", (unsigned long)status);
    }
    return result;
}
