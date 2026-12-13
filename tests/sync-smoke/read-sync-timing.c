#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <stdlib.h>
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

static int read_blt_samples(PFND3DKMT_ESCAPE escape, D3DKMT_HANDLE adapter)
{
    puts("node,fence,parked,build_qpc,submit_qpc,defer_qpc,copy_start_qpc,copy_end_qpc,complete_qpc,"
         "reader_at_defer,reader_at_copy,reader_done_at_copy,release_flags,reader_ack_frame,reader_ack_qpc,"
         "dst_resource_id,observed_frame,observed_paths");
    for (UINT index = 0; index < VIOGPU_SYNC_BLT_SAMPLE_COUNT; ++index) {
        VIOGPU_ESCAPE data = {
            .Type = VIOGPU_SYNC_BLT_SAMPLE,
            .DataLength = sizeof(VIOGPU_SYNC_BLT_SAMPLE_REQ),
            .SyncBltSample.Index = index,
        };
        D3DKMT_ESCAPE call = {
            .hAdapter = adapter,
            .Type = D3DKMT_ESCAPE_DRIVERPRIVATE,
            .pPrivateDriverData = &data,
            .PrivateDriverDataSize = sizeof(data),
        };
        const NTSTATUS status = escape(&call);
        if (status != 0) {
            fprintf(stderr, "VirtIO GPU SyncBltSample escape failed 0x%08lx\n", (unsigned long)status);
            return 1;
        }
        const VIOGPU_SYNC_BLT_SAMPLE_REQ item = data.SyncBltSample;
        if (!item.CompleteQpc)
            break;
        printf("%lu,%lu,%lu,%llu,%llu,%llu,%llu,%llu,%llu,%lu,%lu,%lu,%lu,%lu,%llu,%lu,%lu,%lu\n",
               item.Node, item.Fence, item.Parked, item.BuildQpc, item.SubmitQpc, item.DeferQpc,
               item.CopyStartQpc, item.CopyEndQpc, item.CompleteQpc, item.ReaderAtDefer,
               item.ReaderAtCopy, item.ReaderDoneAtCopy, item.ReleaseFlags, item.ReaderAckFrame, item.ReaderAckQpc,
               item.DstResourceId, item.ObservedFrame, item.ObservedPaths);
    }
    return 0;
}

static int read_dwm_stats(PFND3DKMT_ESCAPE escape, D3DKMT_HANDLE adapter)
{
    VIOGPU_ESCAPE data = { .Type = VIOGPU_DWM_OBSERVE_STATS, .DataLength = sizeof(data.DwmObserveStats) };
    D3DKMT_ESCAPE call = {
        .hAdapter = adapter,
        .Type = D3DKMT_ESCAPE_DRIVERPRIVATE,
        .pPrivateDriverData = &data,
        .PrivateDriverDataSize = sizeof(data),
    };
    const NTSTATUS status = escape(&call);
    if (status != 0) {
        fprintf(stderr, "VirtIO GPU DwmObserveStats escape failed 0x%08lx\n", (unsigned long)status);
        return 1;
    }
    const VIOGPU_DWM_OBSERVE_STATS_REQ stats = data.DwmObserveStats;
    printf("DwmObservation: batches=%llu accepted=%llu rejected=%llu outside_frame=%llu "
           "exact=%llu same_resource=%llu not_open=%llu handle_mismatch=%llu ambiguous=%llu\n",
           stats.Batches, stats.Reads, stats.Rejected, stats.OutsideFrame, stats.Exact, stats.SameResource,
           stats.NotOpen, stats.HandleMismatch, stats.Ambiguous);
    return 0;
}

static int read_dwm_ids(PFND3DKMT_ESCAPE escape, D3DKMT_HANDLE adapter)
{
    puts("resource_id,paths,last_frame,exact,same_resource,not_open,handle_mismatch,ambiguous");
    for (UINT index = 0; index < VIOGPU_DWM_OBSERVE_ID_COUNT; ++index) {
        VIOGPU_ESCAPE data = {
            .Type = VIOGPU_DWM_OBSERVE_ID,
            .DataLength = sizeof(VIOGPU_DWM_OBSERVE_ID_REQ),
            .DwmObserveId.Index = index,
        };
        D3DKMT_ESCAPE call = {
            .hAdapter = adapter,
            .Type = D3DKMT_ESCAPE_DRIVERPRIVATE,
            .pPrivateDriverData = &data,
            .PrivateDriverDataSize = sizeof(data),
        };
        const NTSTATUS status = escape(&call);
        if (status != 0) {
            fprintf(stderr, "VirtIO GPU DwmObserveId escape failed 0x%08lx\n", (unsigned long)status);
            return 1;
        }
        const VIOGPU_DWM_OBSERVE_ID_REQ id = data.DwmObserveId;
        if (id.ResourceId) {
            printf("%lu,%lu,%lu,%llu,%llu,%llu,%llu,%llu\n", id.ResourceId, id.Paths, id.LastFrame,
                   id.Exact, id.SameResource, id.NotOpen, id.HandleMismatch, id.Ambiguous);
        }
    }
    return 0;
}

static int read_blt_provenance(PFND3DKMT_ESCAPE escape, D3DKMT_HANDLE adapter)
{
    puts("allocation_id,resource_id,resource_type,standard_type,roles,create_pid,first_open_pid,last_open_pid,"
         "dwm_open_pid,open_count,backing_pages,width,height,backing_tag,create_qpc,backing_qpc,backing_end_qpc,destroy_qpc");
    for (UINT index = 0; index < VIOGPU_BLT_PROVENANCE_COUNT; ++index) {
        VIOGPU_ESCAPE data = {
            .Type = VIOGPU_BLT_PROVENANCE,
            .DataLength = sizeof(VIOGPU_BLT_PROVENANCE_REQ),
            .BltProvenance.Index = index,
        };
        D3DKMT_ESCAPE call = {
            .hAdapter = adapter,
            .Type = D3DKMT_ESCAPE_DRIVERPRIVATE,
            .pPrivateDriverData = &data,
            .PrivateDriverDataSize = sizeof(data),
        };
        const NTSTATUS status = escape(&call);
        if (status != 0) {
            fprintf(stderr, "VirtIO GPU BltProvenance escape failed 0x%08lx\n", (unsigned long)status);
            return 1;
        }
        const VIOGPU_BLT_PROVENANCE_REQ row = data.BltProvenance;
        if (row.AllocationId) {
            printf("%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%llu,%llu,%llu,%llu,%llu\n",
                   row.AllocationId, row.ResourceId, row.ResourceType, row.StandardType, row.Roles,
                   row.CreatePid, row.FirstOpenPid, row.LastOpenPid, row.DwmOpenPid, row.OpenCount,
                   row.BackingPages, row.Width, row.Height, row.BackingTag, row.CreateQpc,
                   row.BackingQpc, row.BackingEndQpc, row.DestroyQpc);
        }
    }
    return 0;
}

static int read_cdd_routes(PFND3DKMT_ESCAPE escape, D3DKMT_HANDLE adapter)
{
    puts("kind,pid,owner_pid,standard_type,surface_type,format,width,height,pitch,status,flags,resource_id,"
         "has_destination,blob,coherent,source_standard_type,source_surface_type,source_resource_id,"
         "source_flags,qpc,present_qpc,fence");
    for (UINT index = 0; index < VIOGPU_CDD_ROUTE_COUNT; ++index) {
        VIOGPU_ESCAPE data = {
            .Type = VIOGPU_CDD_ROUTE, .DataLength = sizeof(VIOGPU_CDD_ROUTE_REQ), .CddRoute.Index = index,
        };
        D3DKMT_ESCAPE call = {
            .hAdapter = adapter, .Type = D3DKMT_ESCAPE_DRIVERPRIVATE,
            .pPrivateDriverData = &data, .PrivateDriverDataSize = sizeof(data),
        };
        const NTSTATUS status = escape(&call);
        if (status != 0) {
            fprintf(stderr, "VirtIO GPU CddRoute escape failed 0x%08lx\n", (unsigned long)status);
            return 1;
        }
        const VIOGPU_CDD_ROUTE_REQ r = data.CddRoute;
        if (r.Qpc) {
            printf("%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,0x%08lx,0x%08lx,%lu,%lu,%lu,%lu,"
                   "%lu,%lu,%lu,0x%lx,%llu,%llu,%lu\n",
                   r.Kind, r.ProcessId, r.OwnerPid, r.StandardType, r.SurfaceType, r.Format,
                   r.Width, r.Height, r.Pitch, r.Status, r.PresentFlags, r.ResourceId,
                   r.HasDestination, r.Blob, r.Coherent, r.SourceStandardType, r.SourceSurfaceType,
                   r.SourceResourceId, r.SourceFlags, r.Qpc, r.PresentQpc, r.Index);
        }
    }
    return 0;
}

static int read_phase_samples(PFND3DKMT_ESCAPE escape, D3DKMT_HANDLE adapter, unsigned seconds)
{
    VIOGPU_ESCAPE data = { .Type = VIOGPU_PHASE_SAMPLE, .DataLength = sizeof(data.PhaseSample) };
    D3DKMT_ESCAPE call = {
        .hAdapter = adapter, .Type = D3DKMT_ESCAPE_DRIVERPRIVATE,
        .pPrivateDriverData = &data, .PrivateDriverDataSize = sizeof(data),
    };
    ULONGLONG end = GetTickCount64() + seconds * 1000ull;
    ULONGLONG index = 0;
    unsigned ticks = 0;
    puts("index,kind,qpc,submit_qpc,sequence,period_100ns,missed_deadlines,resource_id");
    while (GetTickCount64() < end) {
        VIOGPU_PHASE_SAMPLE_REQ *sample = &data.PhaseSample;
        sample->Index = index;
        const NTSTATUS status = escape(&call);
        if (status < 0 || !sample->Index || sample->Index < index) {
            fprintf(stderr, "Phase sample unavailable 0x%08lx\n", (unsigned long)status);
            return 1;
        }
        if (index && sample->Index != index)
            fprintf(stderr, "Lost %llu timing records\n", sample->Index - index);
        index = sample->Index;
        if (!sample->Kind) {
            Sleep(60);
            continue;
        }
        ticks += sample->Kind == 1;
        printf("%llu,%lu,%llu,%llu,%llu,%llu,%llu,%lu\n", index++, sample->Kind,
               sample->Qpc, sample->SubmitQpc, sample->Sequence, sample->Period100ns,
               sample->MissedDeadlines, sample->ResourceId);
    }
    return ticks ? 0 : 1;
}

static int read_vsync_samples(PFND3DKMT_ESCAPE escape, HMODULE gdi, D3DKMT_HANDLE adapter, unsigned seconds)
{
    PFND3DKMT_WAITFORVERTICALBLANKEVENT wait_vblank =
        (void *)GetProcAddress(gdi, "D3DKMTWaitForVerticalBlankEvent");
    const D3DKMT_WAITFORVERTICALBLANKEVENT blank = { .hAdapter = adapter };
    VIOGPU_ESCAPE data = { .Type = VIOGPU_VSYNC_SAMPLE, .DataLength = sizeof(data.VsyncSample) };
    D3DKMT_ESCAPE call = {
        .hAdapter = adapter,
        .Type = D3DKMT_ESCAPE_DRIVERPRIVATE,
        .pPrivateDriverData = &data,
        .PrivateDriverDataSize = sizeof(data),
    };

    puts("qpc,sequence,vsync_100ns,callback_100ns,period_100ns,missed_deadlines");
    ULONGLONG last = 0;
    const ULONGLONG end = GetTickCount64() + seconds * 1000ULL;
    do {
        const NTSTATUS status = escape(&call);
        if (status != 0) {
            fprintf(stderr, "VirtIO GPU VsyncSample escape failed 0x%08lx\n", (unsigned long)status);
            return 1;
        }
        const VIOGPU_VSYNC_SAMPLE_REQ row = data.VsyncSample;
        if (row.Period100ns && row.Sequence != last) {
            LARGE_INTEGER qpc;
            QueryPerformanceCounter(&qpc);
            printf("%lld,%llu,%llu,%llu,%llu,%llu\n", qpc.QuadPart, row.Sequence, row.Vsync100ns,
                   row.Callback100ns, row.Period100ns, row.MissedDeadlines);
            fflush(stdout);
            last = row.Sequence;
        }

        if (wait_vblank && wait_vblank(&blank) != 0) {
            fputs("WaitForVerticalBlank unavailable. Sampling reported tick sequences periodically.\n", stderr);
            wait_vblank = NULL;
        }
        if (!wait_vblank)
            Sleep(5);
    } while (GetTickCount64() < end);
    return last ? 0 : 1;
}

int main(int argc, char **argv)
{
    const int samples = argc == 2 && strcmp(argv[1], "--ring-samples") == 0;
    const int blt_samples = argc == 2 && strcmp(argv[1], "--blt-samples") == 0;
    const int dwm_stats = argc == 2 && strcmp(argv[1], "--dwm-observe-stats") == 0;
    const int dwm_ids = argc == 2 && strcmp(argv[1], "--dwm-observe-ids") == 0;
    const int provenance = argc == 2 && strcmp(argv[1], "--blt-provenance") == 0;
    const int cdd_routes = argc == 2 && strcmp(argv[1], "--cdd-routes") == 0;
    unsigned vsync_seconds = 0;
    const int phase = argc == 3 && !strcmp(argv[1], "--phase-samples");
    if (phase || (argc == 3 && !strcmp(argv[1], "--vsync-samples"))) {
        char *end;
        const unsigned long seconds = strtoul(argv[2], &end, 10);
        if (*end || seconds == 0 || seconds > 120)
            return 1;
        vsync_seconds = (unsigned)seconds;
    }
    if (argc != 1 && !samples && !blt_samples && !dwm_stats && !dwm_ids && !provenance && !cdd_routes && !vsync_seconds)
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
            if (phase) {
                result = read_phase_samples(escape, request.hAdapter, vsync_seconds);
            } else if (vsync_seconds) {
                result = read_vsync_samples(escape, gdi, request.hAdapter, vsync_seconds);
            } else if (samples) {
                result = read_ring_samples(escape, request.hAdapter);
            } else if (blt_samples) {
                result = read_blt_samples(escape, request.hAdapter);
            } else if (dwm_stats) {
                result = read_dwm_stats(escape, request.hAdapter);
            } else if (dwm_ids) {
                result = read_dwm_ids(escape, request.hAdapter);
            } else if (cdd_routes) {
                result = read_cdd_routes(escape, request.hAdapter);
            } else if (provenance) {
                result = read_blt_provenance(escape, request.hAdapter);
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
