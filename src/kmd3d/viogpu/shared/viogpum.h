/*
 * Copyright (C) 2019-2020 Red Hat, Inc.
 *
 * Written By: Vadim Rozenfeld <vrozenfe@redhat.com>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met :
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and / or other materials provided with the distribution.
 * 3. Neither the names of the copyright holders nor the names of their contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#pragma once

#include <d3dkmthk.h>

// ================= UMD <-> KMD POINTER/HANDLE TRANSPORT
//
// A 32-bit (WOW) UMD and a 64-bit KMD must agree on the byte layout of every
// structure crossing this interface, so user-mode addresses and handles are
// carried in fixed 64-bit fields rather than in pointer-sized ones.  Use the
// helpers below instead of open-coding the casts: the UMD packs with
// VioGpuUmPtr()/VioGpuUmHandle(), the KMD unpacks with VIOGPU_UM_PTR_AS()/
// VioGpuUmHandleValue().  The two-step cast through ULONG_PTR is deliberate --
// it is what makes the round trip lossless in a 32-bit process.

typedef ULONGLONG VIOGPU_UM_PTR;    // user-mode VA, zero-extended
typedef ULONGLONG VIOGPU_UM_HANDLE; // user-mode HANDLE, zero-extended

// Pack (user mode).
static __inline VIOGPU_UM_PTR VioGpuUmPtr(const void *p)
{
    return (VIOGPU_UM_PTR)(ULONG_PTR)p;
}

static __inline VIOGPU_UM_HANDLE VioGpuUmHandle(HANDLE h)
{
    return (VIOGPU_UM_HANDLE)(ULONG_PTR)h;
}

// Unpack (kernel mode).  The pointer form is a macro because the caller picks
// the target type; C++ will not implicitly convert the void * an inline
// function would have to return.
#define VIOGPU_UM_PTR_AS(type, v) ((type)(ULONG_PTR)(v))

static __inline HANDLE VioGpuUmHandleValue(VIOGPU_UM_HANDLE v)
{
    return (HANDLE)(ULONG_PTR)v;
}

#pragma pack(1)
typedef struct _VIOGPU_BOX
{
    ULONG x;
    ULONG y;
    ULONG z;
    ULONG width;
    ULONG height;
    ULONG depth;
} VIOGPU_BOX;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_BLOB_INFO {
    ULONG width;
    ULONG height;
    ULONG format;
    ULONG bind; // Same as virgl
    ULONG strides[4];
    ULONG offsets[4];
} VIOGPU_BLOB_INFO, *PVIOGPU_BLOB_INFO;
#pragma pack()

// ================= QueryAdapterInfo UMDRIVERPRIVATE
#define VIOGPU_IAM 0x56696f475055 // Identifier for queryadapterinfo (VioGPU as hex)

#define VIOGPU_CAPSET_GFXSTREAM_VULKAN 3
#define VIOGPU_CAPSET_VENUS 4
#define VIOGPU_CAPSET_NEPTUNE 7

typedef struct _VIOGPU_ADAPTERINFO
{
    ULONGLONG IamVioGPU; // Should be set by driver to VIOGPU_IAM
    struct
    {
        UINT Supports3d : 1;
        UINT HasShmem : 1;
        UINT Wddm2 : 1;    // KMD uses GpuMmu: blob map/unmap takes the BY_ID wire
        UINT SharedBarViews : 1;
        UINT Reserved : 28;
    } Flags;
    ULONGLONG SupportedCapsetIDs;
    LUID AdapterLuid;
} VIOGPU_ADAPTERINFO;

// ================= ESCAPES
#define VIOGPU_GET_DEVICE_ID         0x000
#define VIOGPU_GET_CUSTOM_RESOLUTION 0x001
#define VIOGPU_GET_CAPS              0x002
#define VIOGPU_GET_PCI_INFO          0x003

#define VIOGPU_RES_INFO              0x100
#define VIOGPU_RES_BUSY              0x101
#define VIOGPU_SHMEM_INFO            0x102
#define VIOGPU_RES_RELEASE_WINDOW    0x103
#define VIOGPU_RES_QUERY_INFO         0x104
#define VIOGPU_RES_ACQUIRE_VIEW       0x105
#define VIOGPU_RES_RELEASE_VIEW       0x106

#define VIOGPU_CTX_INIT              0x200

#define VIOGPU_BLIT_INIT             0x300

// Submit an empty GPU-done fence on an event ring (>= NPT_EVENT_RING_BASE) and
// signal EventUM from the completion DPC when the host retires it.  Because an
// event-ring fence's used-ring response is deferred by the host until real GPU
// completion, EventUM fires exactly when the frame's render finished on the GPU
// -- the async present-completion wait the UMD blocks on before the flip.
#define VIOGPU_SUBMIT_PRESENT_FENCE  0x400

// Monitored-fence gate arm (D3D12 DDI path).  Like SUBMIT_PRESENT_FENCE the
// KMD submits an empty fenced SUBMIT_3D on the requested event ring, but
// instead of signalling a UM event at retirement it fires the returned Token:
// a later DMA packet carrying VIOGPU_CMD_GATE{Token} (submitted on the D3D12
// queue's kernel context) holds its DMA completion until the token fires.
// dxgkrnl orders the runtime's monitored-fence signal packets behind context
// DMA, so gating that DMA on real GPU completion makes every app fence
// (queue::Signal -> SetEventOnCompletion / GetCompletedValue) GPU-true.
#define VIOGPU_ARM_GATE              0x401

// Mark the calling thread's present-fence stamp (the token the preceding
// SUBMIT_PRESENT_FENCE escape stamped on this thread) as PACKET-GATED: the
// flip present that consumes the stamp parks its own DMA packet until the
// token retires at real host-GPU completion, instead of the UMD blocking
// the present thread on a CPU wait.  dxgkrnl (and through it the
// compositor's frame-ready view) keys on the present packet's completion,
// so parking it restores real-hardware semantics -- packet completion ==
// GPU completion -- while the app's CPU keeps building the next frame.
// Returns STATUS_NOT_FOUND when the thread has no stamp (the fence had
// already completed, or an older KMD): the UMD then falls back to its CPU
// wait for that frame.  No payload.
#define VIOGPU_PRESENT_GATE_HINT     0x402
#define VIOGPU_RING_FENCE            0x403
#define VIOGPU_SYNC_TIMING           0x404
#define VIOGPU_SYNC_RING_SAMPLE      0x405
#define VIOGPU_DIRECT_FENCE_PROBE    0x406
#define VIOGPU_VENUS_RING_WAKE      0x407
#define VIOGPU_VENUS_QUEUE_EVENT    0x408
#define VIOGPU_VENUS_QUEUE_STATUS   0x409
#define VIOGPU_VENUS_QUEUE_MARKER   0x40A
#define VIOGPU_VENUS_QUEUE_EVENT_PAIR 0x40B
#define VIOGPU_CONTEXT_GATE_PROBE    0x40C
#define VIOGPU_BLT_COPY_NODE         0x40D
#define VIOGPU_SYNC_BLT_SAMPLE       0x40E
#define VIOGPU_DWM_OBSERVE           0x40F
#define VIOGPU_DWM_OBSERVE_STATS     0x410
#define VIOGPU_DWM_OBSERVE_ID        0x411
#define VIOGPU_BLT_PROVENANCE        0x412
#define VIOGPU_BLT_STAGING_IMMEDIATE 0x413
#define VIOGPU_CDD_ROUTE             0x414
#define VIOGPU_VSYNC_SAMPLE          0x415
#define VIOGPU_PHASE_SAMPLE          0x416

// vgpu: VIOGPU_FB_PRESENT copies a finished frame (B8G8R8A8/X8, CPU memory of
// the calling process) into the KMD's 2D framebuffer resource and scans that
// out with a classic SET_SCANOUT.  Used while dma-buf (blob) scanout of the
// GPU primaries does not reach the host display (egl-headless on NVIDIA);
// the first such escape turns blob scanout off for the adapter.
#define VIOGPU_FB_PRESENT            0x500
// vgpu: stage an asynchronous blt-present copy for the calling thread.  The
// UMD queued a GPU copy of the frame into a persistently mapped readback
// buffer and armed the present fence; the next blt Present on this thread
// becomes PRESENT_WAIT{token} + CPU_BLT, so the KMD copies the pixels into
// DWM's surface after the GPU finished, and the app never waits for it.
/* 0x501/0x502 and VIOGPU_CMD_CPU_BLT: retired asynchronous blt present (numbers stay reserved) */
#define VIOGPU_BLT_ASYNC             0x501
// vgpu: the GPU finished the readback of the VIOGPU_BLT_ASYNC job that
// returned this token (the UMD saw its fence complete); retire it.
#define VIOGPU_BLT_READY             0x502
// Id == 0 begins a compositor frame and returns its ID; a nonzero ID retires it.
#define VIOGPU_DWM_FRAME             0x503
#define VIOGPU_BLT_SHADOW            0x504
#define VIOGPU_BLT_BAR_SOURCE        0x505
#define VIOGPU_BLT_BAR_LEASE         0x506
#define VIOGPU_BLT_BAR_WRITE_MARKER  0x508
#define VIOGPU_BLT_BAR_ABANDON_TEST  0x507

#pragma pack(1)
typedef struct _VIOGPU_DISP_MODE
{
    USHORT XResolution;
    USHORT YResolution;
} VIOGPU_DISP_MODE, *PVIOGPU_DISP_MODE;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_PARAM_REQ
{
    ULONG ParamId;
    UINT64 Value;
} VIOGPU_PARAM_REQ;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_CAPSET_REQ
{
    ULONG CapsetId;
    ULONG Version;
    ULONG Size;
    VIOGPU_UM_PTR Capset; // output buffer, Size bytes
} VIOGPU_CAPSET_REQ;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_PCI_INFO_REQ
{
    ULONG Domain;
    ULONG Bus;
    ULONG Dev;
    ULONG Func;
} VIOGPU_PCI_INFO_REQ;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_RES_INFO_REQ
{
    D3DKMT_HANDLE ResHandle;
    ULONG Id;

    BOOL IsBlob;
    BOOL IsCreated;
    BOOL InfoValid;

    VIOGPU_BLOB_INFO Info;

    ULONG BlobMem;
    ULONGLONG BlobId;
    ULONGLONG Size;

    // Out: for a mappable blob the KMD owns shmem placement -- VidMm locks
    // return system staging pages under GpuMmu, never the BAR window -- and
    // maps BAR+offset into the calling process here.  The UMD must use this VA
    // instead of D3DKMTLock when it is nonzero.
    ULONGLONG UserVa;

    // In: the creator's allocation lookup cookie.  Handle-based resolution is
    // unreliable under GpuMmu -- GetHandleData returns NULL and KMT-map
    // entries race handle reuse, which resolves a RES_INFO onto a different
    // allocation and adopts its res_id.  Nonzero means the KMD resolves
    // through its cookie map first.  The cookie names an allocation but does
    // not authorize it: the KMD still requires the allocation to be open on
    // the calling device.
    ULONGLONG LookupCookie;
} VIOGPU_RES_INFO_REQ;
#pragma pack()

#pragma pack(1)
// Occupancy of the hostmem-BAR shmem suballocator (the window behind
// ShmemAlloc).  The BAR is a fixed segment with no VidMm eviction, so the
// bulk consumer -- the UMD's shmem-backed D3D12 heaps -- reads this to
// stay clear of the tail that allocations with no fallback (ring upload
// growth, map-shadow pool chunks) rely on.
typedef struct _VIOGPU_SHMEM_INFO_REQ
{
    ULONGLONG TotalBytes; // out: shmem window size (0 = no shmem)
    ULONGLONG UsedBytes;  // out: bytes currently allocated from it
} VIOGPU_SHMEM_INFO_REQ;
#pragma pack()

#pragma pack(1)
// Release a mappable blob's BAR window while the blob stays alive: the
// calling process's user mapping is torn down, the host unmap is queued,
// and the window returns to ShmemAlloc.  Legal whenever no Map is
// outstanding -- D3D12's last Unmap deallocates the CPU VA range and a
// later Map may return a different address -- and the host GPU reaches
// the blob through its own memory, never through the BAR.  The next
// RES_INFO re-places the blob and hands out a fresh UserVa.  Returns
// STATUS_DEVICE_BUSY if another live process still holds a mapping.
typedef struct _VIOGPU_RES_RELEASE_REQ
{
    D3DKMT_HANDLE ResHandle;
    // Authoritative identity, resolved cookie-first exactly as RES_INFO.
    ULONGLONG LookupCookie;
} VIOGPU_RES_RELEASE_REQ;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_RES_BUSY_REQ
{
    D3DKMT_HANDLE ResHandle;
    BOOL Wait;
    BOOL IsBusy;
} VIOGPU_RES_BUSY_REQ;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_CTX_INIT_REQ
{
    UINT CapsetID;
    UINT NumRings;
    UCHAR DebugName[64];
    UINT CtxId; // out: virtio context id of the created context
} VIOGPU_CTX_INIT_REQ;
#pragma pack()

typedef struct _VIOGPU_BLIT_PRESENT VIOGPU_BLIT_PRESENT, *PVIOGPU_BLIT_PRESENT;

#pragma pack(1)
typedef struct _VIOGPU_BLIT_INIT_REQ
{
    VIOGPU_UM_HANDLE EventUM;
    VIOGPU_UM_HANDLE EventKM;
    VIOGPU_UM_PTR pBlitPresent; // PVIOGPU_BLIT_PRESENT
} VIOGPU_BLIT_INIT_REQ;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_PRESENT_FENCE_REQ
{
    VIOGPU_UM_HANDLE EventUM; // UMD auto-reset event the KMD signals from the
                              // completion DPC
    ULONG RingIdx;            // event ring (>= NPT_EVENT_RING_BASE) to carry the fence

    // Optional second event: the APP'S OWN wait event (SetEventOnCompletion
    // hEvent).  When nonzero and referenceable, the completion DPC KeSetEvents
    // it directly -- before EventUM -- removing the UMD waiter-thread hop
    // (KMD DPC -> waiter wake -> SetEvent(app)) from the app's wake path.
    // EventUM keeps its role as the UMD waiter's bookkeeping wake (token
    // release).  DirectOk (out) reports whether the KMD took the reference;
    // when clear the UMD waiter signals the app event itself.
    VIOGPU_UM_HANDLE AppEventUM;
    ULONG DirectOk; // out
} VIOGPU_PRESENT_FENCE_REQ;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_GATE_ARM_REQ
{
    ULONG RingIdx;    // event ring (>= NPT_EVENT_RING_BASE) to carry the fence
    ULONGLONG Token;  // out: gate token for the matching VIOGPU_CMD_GATE
} VIOGPU_GATE_ARM_REQ;

#define VIOGPU_RING_FENCE_PAYLOAD_SIZE 64
typedef struct _VIOGPU_RING_FENCE_REQ
{
    VIOGPU_UM_HANDLE EventUM;
    ULONG RingIdx;
    ULONG CommandSize;
    UCHAR Command[VIOGPU_RING_FENCE_PAYLOAD_SIZE];
} VIOGPU_RING_FENCE_REQ;

typedef struct _VIOGPU_QUEUE_EVENT_REQ
{
    VIOGPU_UM_HANDLE EventUM;
    ULONGLONG Retired;
    ULONG RingIdx;
    ULONG Failed;
} VIOGPU_QUEUE_EVENT_REQ;

typedef struct _VIOGPU_QUEUE_EVENT_PAIR_REQ
{
    VIOGPU_QUEUE_EVENT_REQ Event;
    VIOGPU_UM_HANDLE GuardEventUM;
} VIOGPU_QUEUE_EVENT_PAIR_REQ;

typedef struct _VIOGPU_QUEUE_MARKER_REQ
{
    ULONGLONG Sequence; // Zero requests a waiter wake without advancing the retirement serial.
    ULONG RingIdx;
    ULONG CommandSize;
    UCHAR Command[VIOGPU_RING_FENCE_PAYLOAD_SIZE];
} VIOGPU_QUEUE_MARKER_REQ;

#define VIOGPU_DIRECT_FENCE_PROBE_VALUE 0x5146524E00000001ull
typedef struct _VIOGPU_CONTEXT_GATE_PROBE_REQ
{
    ULONGLONG Parked;
    ULONGLONG Admitted;
    ULONGLONG SameContextBlocked;
    ULONGLONG WindowRejected;
    ULONGLONG BodyRejected;
    ULONGLONG KicksSubmitted;
    ULONGLONG KicksDispatched;
} VIOGPU_CONTEXT_GATE_PROBE_REQ;

typedef struct _VIOGPU_DIRECT_FENCE_PROBE_REQ
{
    ULONGLONG MarkersRetired;
    ULONGLONG PagingSignals;
    ULONGLONG PagingWrites;
    ULONGLONG AdmittedBehindMarker;
    ULONGLONG BlockedBehindMarker;
    ULONGLONG Flags;
    ULONGLONG CpuRingWakes;
    ULONG MarkerNode;
    ULONG Reserved;
    ULONGLONG DedicatedNodeRetirements;
} VIOGPU_DIRECT_FENCE_PROBE_REQ;

#define VIOGPU_DIRECT_FENCE_CPU_WAKE 0x1
#define VIOGPU_DIRECT_FENCE_MARKER_NODE 0x2
#define VIOGPU_VENUS_NOTIFY_RING_OPCODE 190
typedef struct _VIOGPU_VENUS_RING_WAKE_REQ
{
    ULONGLONG RingId;
    ULONG Sequence;
} VIOGPU_VENUS_RING_WAKE_REQ;

typedef struct _VIOGPU_PHASE_SAMPLE_REQ
{
    ULONGLONG Index;
    ULONGLONG Qpc;
    ULONGLONG SubmitQpc;
    ULONGLONG Sequence;
    ULONGLONG Period100ns;
    ULONGLONG MissedDeadlines;
    ULONG Kind;
    ULONG ResourceId;
} VIOGPU_PHASE_SAMPLE_REQ;

typedef struct _VIOGPU_VSYNC_SAMPLE_REQ
{
    ULONGLONG Sequence;
    ULONGLONG Vsync100ns;
    ULONGLONG Callback100ns;
    ULONGLONG Period100ns;
    ULONGLONG MissedDeadlines;
} VIOGPU_VSYNC_SAMPLE_REQ;

typedef struct _VIOGPU_SYNC_TIMING_REQ
{
    ULONGLONG QpcFrequency;
    ULONGLONG RingCount;
    ULONGLONG RingTicks;
    ULONGLONG SlowRingCount;
    ULONGLONG RingWithBltCount;
    ULONGLONG SlowRingWithoutBltCount;
    ULONGLONG BltCount;
    ULONGLONG BltTicks;
    ULONGLONG SlowBltCount;
    ULONGLONG BltParkedCount;
    ULONGLONG RingPublishTicks;
    ULONGLONG RingIrqSamples;
    ULONGLONG RingIrqToReplyTicks;
} VIOGPU_SYNC_TIMING_REQ;

#define VIOGPU_SYNC_RING_SAMPLE_COUNT 16
typedef struct _VIOGPU_SYNC_RING_SAMPLE_REQ
{
    ULONG Index;
    ULONG Context;
    ULONG Ring;
    ULONG PayloadSize;
    ULONGLONG Fence;
    ULONGLONG QpcFrequency;
    ULONGLONG SubmitToPublish;
    ULONGLONG PublishToReply;
    ULONGLONG LastIrqToReply;
} VIOGPU_SYNC_RING_SAMPLE_REQ;

#define VIOGPU_SYNC_BLT_SAMPLE_COUNT 128
#define VIOGPU_SYNC_BLT_READER_IDLE 0x1
#define VIOGPU_SYNC_BLT_FRAME_DEADLINE 0x2
#define VIOGPU_SYNC_BLT_COPY_DEADLINE 0x4
#define VIOGPU_SYNC_BLT_FLUSH 0x8
#define VIOGPU_SYNC_BLT_STAGING_IMMEDIATE 0x10
#define VIOGPU_DWM_OBSERVE_SRV     0x01
#define VIOGPU_DWM_OBSERVE_DISPATCH 0x02
#define VIOGPU_DWM_OBSERVE_COPY     0x04
#define VIOGPU_DWM_OBSERVE_RESOLVE  0x08
#define VIOGPU_DWM_OBSERVE_STRETCH  0x10
#define VIOGPU_DWM_OBSERVE_MASK     0x1f
#define VIOGPU_DWM_OBSERVE_BATCH    11

typedef struct _VIOGPU_DWM_READ_SURFACE
{
    D3DKMT_HANDLE Allocation;
    ULONG ResourceId;
} VIOGPU_DWM_READ_SURFACE;

typedef struct _VIOGPU_DWM_OBSERVE_REQ
{
    ULONG Frame;
    ULONG Paths;
    ULONG Count;
    VIOGPU_DWM_READ_SURFACE Surfaces[VIOGPU_DWM_OBSERVE_BATCH];
} VIOGPU_DWM_OBSERVE_REQ;

typedef struct _VIOGPU_DWM_OBSERVE_STATS_REQ
{
    ULONGLONG Batches;
    ULONGLONG Reads;
    ULONGLONG Rejected;
    ULONGLONG OutsideFrame;
    ULONGLONG Exact;
    ULONGLONG SameResource;
    ULONGLONG NotOpen;
    ULONGLONG HandleMismatch;
    ULONGLONG Ambiguous;
} VIOGPU_DWM_OBSERVE_STATS_REQ;

#define VIOGPU_DWM_OBSERVE_ID_COUNT 512
typedef struct _VIOGPU_DWM_OBSERVE_ID_REQ
{
    ULONG Index;
    ULONG ResourceId;
    ULONG Paths;
    ULONG LastFrame;
    ULONGLONG Exact;
    ULONGLONG SameResource;
    ULONGLONG NotOpen;
    ULONGLONG HandleMismatch;
    ULONGLONG Ambiguous;
} VIOGPU_DWM_OBSERVE_ID_REQ;

#define VIOGPU_BLT_PROVENANCE_COUNT 1024
#define VIOGPU_BLT_PROVENANCE_DST       0x01
#define VIOGPU_BLT_PROVENANCE_DWM_READ  0x02
typedef struct _VIOGPU_BLT_PROVENANCE_REQ
{
    ULONG Index;
    ULONG AllocationId;
    ULONG ResourceId;
    ULONG ResourceType;
    ULONG StandardType;
    ULONG Roles;
    ULONG CreatePid;
    ULONG FirstOpenPid;
    ULONG LastOpenPid;
    ULONG DwmOpenPid;
    ULONG OpenCount;
    ULONG BackingPages;
    ULONG Width;
    ULONG Height;
    ULONGLONG BackingTag;
    ULONGLONG CreateQpc;
    ULONGLONG BackingQpc;
    ULONGLONG BackingEndQpc;
    ULONGLONG DestroyQpc;
} VIOGPU_BLT_PROVENANCE_REQ;

#define VIOGPU_CDD_ROUTE_COUNT 768
#define VIOGPU_CDD_TEXTURE_SHIFT 3
#define VIOGPU_CDD_ROUTE_REQUEST 1
#define VIOGPU_CDD_ROUTE_PRESENT 2
#define VIOGPU_CDD_ROUTE_COMPLETE 3
typedef struct _VIOGPU_CDD_ROUTE_REQ
{
    ULONG Index;
    ULONG Kind;
    ULONG ProcessId;
    ULONG OwnerPid;
    ULONG StandardType;
    ULONG SurfaceType;
    ULONG Format;
    ULONG Width;
    ULONG Height;
    ULONG Pitch;
    ULONG Status;
    ULONG PresentFlags;
    ULONG ResourceId;
    ULONG HasDestination;
    ULONG Blob;
    ULONG Coherent;
    ULONG SourceStandardType;
    ULONG SourceSurfaceType;
    ULONG SourceResourceId;
    ULONG SourceFlags;
    ULONGLONG Qpc;
    ULONGLONG PresentQpc;
} VIOGPU_CDD_ROUTE_REQ;

typedef struct _VIOGPU_SYNC_BLT_SAMPLE_REQ
{
    ULONG Index;
    ULONG Node;
    ULONG Fence;
    ULONG Parked;
    ULONGLONG BuildQpc;
    ULONGLONG SubmitQpc;
    ULONGLONG DeferQpc;
    ULONGLONG CopyStartQpc;
    ULONGLONG CopyEndQpc;
    ULONGLONG CompleteQpc;
    ULONG ReaderAtDefer;
    ULONG ReaderAtCopy;
    ULONG ReaderDoneAtCopy;
    ULONG ReleaseFlags;
    ULONG ReaderAckFrame;
    ULONGLONG ReaderAckQpc;
    ULONG DstResourceId;
    ULONG ObservedFrame;
    ULONG ObservedPaths;
} VIOGPU_SYNC_BLT_SAMPLE_REQ;
#pragma pack()

#pragma pack(1)
#pragma pack(1)
typedef struct _VIOGPU_FB_PRESENT_REQ
{
    VIOGPU_UM_PTR Pixels; // first row of the updated box, Pitch bytes apart
    ULONG Width;          // updated box size (the whole frame when DstX = DstY = 0 and it is the mode size)
    ULONG Height;
    ULONG Pitch;
    ULONG Format;         // DXGI_FORMAT
    ULONG DstX;           // top-left of the updated box in the framebuffer
    ULONG DstY;
    ULONG NeedFull;       // out: the KMD framebuffer was (re)created; send the whole frame next time
    ULONG Reserved;       // formerly the framebuffer-only composition marker
} VIOGPU_FB_PRESENT_REQ;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_BLT_ASYNC_REQ
{
    VIOGPU_UM_PTR Pixels; // frame origin in the readback buffer (caller's address space)
    ULONG Pitch;
    ULONG Width;
    ULONG Height;
    ULONG Swizzle;        // 1: pixels are RGBA8, convert to BGRA8
    ULONGLONG Token;      // out: completion token, retired by VIOGPU_BLT_READY
} VIOGPU_BLT_ASYNC_REQ;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_BLT_SHADOW_REQ
{
    VIOGPU_UM_PTR Pixels;
    ULONG Allocation;
    ULONG Pitch;
    ULONG Width;
    ULONG Height;
    ULONG Needed; // out for a request without pixels
} VIOGPU_BLT_SHADOW_REQ;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_BLT_BAR_SOURCE_REQ
{
    ULONGLONG LookupCookie;
    ULONG Allocation;
    ULONG Offset;
    ULONG Pitch;
    ULONG Width;
    ULONG Height;
} VIOGPU_BLT_BAR_SOURCE_REQ;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_BLT_BAR_LEASE_REQ
{
    ULONGLONG LookupCookie;
    VIOGPU_UM_HANDLE CompletionEvent; // zero cancels an unclaimed lease
    ULONGLONG Serial;
    D3DKMT_HANDLE Allocation;
    UINT Width;
    UINT Height;
    ULONGLONG WriteToken;
} VIOGPU_BLT_BAR_LEASE_REQ;
#pragma pack()

typedef struct _VIOGPU_ESCAPE
{
    USHORT Type;
    USHORT DataLength;
    union {
        ULONG Id;
        VIOGPU_DISP_MODE Resolution;
        VIOGPU_PARAM_REQ Parameter;
        VIOGPU_CAPSET_REQ Capset;
        VIOGPU_PCI_INFO_REQ PciInfo;

        VIOGPU_RES_INFO_REQ ResourceInfo;
        VIOGPU_RES_BUSY_REQ ResourceBusy;
        VIOGPU_SHMEM_INFO_REQ ShmemInfo;
        VIOGPU_RES_RELEASE_REQ ResRelease;

        VIOGPU_CTX_INIT_REQ CtxInit;

        VIOGPU_BLIT_INIT_REQ BlitInit;

        VIOGPU_PRESENT_FENCE_REQ PresentFence;

        VIOGPU_GATE_ARM_REQ GateArm;
        VIOGPU_DWM_OBSERVE_REQ DwmObserve;
        VIOGPU_DWM_OBSERVE_STATS_REQ DwmObserveStats;
        VIOGPU_DWM_OBSERVE_ID_REQ DwmObserveId;
        VIOGPU_BLT_PROVENANCE_REQ BltProvenance;
        VIOGPU_CDD_ROUTE_REQ CddRoute;
        VIOGPU_RING_FENCE_REQ RingFence;
        VIOGPU_QUEUE_EVENT_REQ QueueEvent;
        VIOGPU_QUEUE_EVENT_PAIR_REQ QueueEventPair;
        VIOGPU_QUEUE_MARKER_REQ QueueMarker;
        VIOGPU_DIRECT_FENCE_PROBE_REQ DirectFenceProbe;
        VIOGPU_CONTEXT_GATE_PROBE_REQ ContextGateProbe;
        VIOGPU_VENUS_RING_WAKE_REQ VenusRingWake;
        VIOGPU_SYNC_TIMING_REQ SyncTiming;
        VIOGPU_VSYNC_SAMPLE_REQ VsyncSample;
        VIOGPU_PHASE_SAMPLE_REQ PhaseSample;
        VIOGPU_SYNC_RING_SAMPLE_REQ SyncRingSample;
        VIOGPU_SYNC_BLT_SAMPLE_REQ SyncBltSample;

        VIOGPU_FB_PRESENT_REQ FbPresent;

        VIOGPU_BLT_ASYNC_REQ BltAsync;
        VIOGPU_BLT_SHADOW_REQ BltShadow;
        VIOGPU_BLT_BAR_SOURCE_REQ BltBarSource;
        VIOGPU_BLT_BAR_LEASE_REQ BltBarLease;
    } DUMMYUNIONNAME;
} VIOGPU_ESCAPE, *PVIOGPU_ESCAPE;
#pragma pack()

// ================= CreateResource
#pragma pack(1)
typedef struct _VIOGPU_RESOURCE_3D_OPTIONS
{
    ULONG target;
    ULONG format;
    ULONG bind;
    ULONG width;
    ULONG height;
    ULONG depth;
    ULONG array_size;
    ULONG last_level;
    ULONG nr_samples;
    ULONG flags;
} VIOGPU_RESOURCE_3D_OPTIONS;
#pragma pack()

#define VIOGPU_BLOB_MEM_GUEST             0x0001
#define VIOGPU_BLOB_MEM_HOST3D            0x0002
#define VIOGPU_BLOB_MEM_HOST3D_GUEST      0x0003

#define VIOGPU_BLOB_FLAG_USE_MAPPABLE     0x0001
#define VIOGPU_BLOB_FLAG_USE_SHAREABLE    0x0002
//#define VIOGPU_BLOB_FLAG_USE_CROSS_DEVICE 0x0004
#define VIOGPU_BLOB_FLAG_PINNED           0x0008
// Blob that exists only so its resource owns a kernel allocation: no res_id is
// minted for it, RESOURCE_CREATE_BLOB is never issued, and neither is the
// RESOURCE_UNREF at destroy.  ID3D12Device1::SetResidencyPriority is serviced
// inside the D3D12 runtime, which rejects an object owning no allocation with
// E_INVALIDARG without ever consulting the driver.
#define VIOGPU_BLOB_FLAG_RESIDENCY_ONLY   0x0010
#pragma pack(1)
typedef struct _VIOGPU_RESOURCE_BLOB_OPTIONS
{
	ULONG blob_mem;
	ULONG blob_flags;
    ULONGLONG blob_id;
} VIOGPU_RESOURCE_BLOB_OPTIONS;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_CREATE_RESOURCE_EXCHANGE
{
    ULONG magic;
} VIOGPU_CREATE_RESOURCE_EXCHANGE;
#pragma pack()

// Import an existing VM-global virtio resource (a shared texture's blob,
// created by another process/device) into this device's context.  The KMD
// does NOT mint a res_id, issue RESOURCE_CREATE_BLOB, or destroy the
// resource: ownership stays with the creating allocation.  Opening the
// allocation attaches the resource to the opening device's virtio context
// (CTX_ATTACH_RESOURCE), which is what forwards the host dmabuf into that
// context's render worker.  Venus analog: dma-buf import.
// Keep in lockstep with virtio-win-mesa/src/virtio/virtio-gpu/wddm_hw.h.
#pragma pack(1)
typedef struct _VIOGPU_RESOURCE_IMPORT_OPTIONS
{
    ULONG res_id;
} VIOGPU_RESOURCE_IMPORT_OPTIONS;
#pragma pack()

// Shared / presentable D3D11 texture backed by a virtio-gpu blob resource
// (Venus model).  The UMD created the host texture with exportable storage
// and staged its dmabuf as a pending blob under blob_id on create_ctx_id
// (the UMD's transport context) via SHARED_EXPORT_BLOB.  The KMD mints a
// res_id and issues RESOURCE_CREATE_BLOB(HOST3D, blob_id) on create_ctx_id
// when the creating device opens the allocation, binding the res_id to the
// dmabuf VM-globally.  primary != 0 marks a flippable scanout primary:
// segment-1 residency, scanout promotion, and FlushToScreen uses
// ScanoutInfo for SET_SCANOUT_BLOB.  The trailing D3D11/dmabuf description
// is opaque to the KMD; it round-trips through the WDDM allocation private
// data so an opening process's UMD can rebuild the texture (paired with
// the res_id from VIOGPU_RES_INFO) via SHARED_OPEN_RES.
// Keep in lockstep with virtio-win-mesa/src/virtio/virtio-gpu/wddm_hw.h.
#pragma pack(1)
typedef struct _VIOGPU_RESOURCE_SHARED_TEXTURE_OPTIONS
{
    // --- blob binding (consumed by the KMD) ---
    ULONGLONG blob_id;
    ULONG create_ctx_id;    // 0 = the opening device's own context
    ULONG primary;
    VIOGPU_BLOB_INFO ScanoutInfo;
    // --- D3D11 + dmabuf rebuild info for opening UMDs (opaque to KMD) ---
    ULONG width;
    ULONG height;
    ULONG mip_levels;
    ULONG array_size;
    ULONG format;           // DXGI_FORMAT
    ULONG sample_count;
    ULONG usage;            // D3D11_USAGE
    ULONG bind_flags;
    ULONG cpu_access_flags;
    ULONG misc_flags;
    ULONG texture_layout;   // D3D11_TEXTURE_LAYOUT
    ULONG plane_count;
    ULONGLONG modifier;     // DRM modifier, or a KMT handle for adopted resources
    ULONGLONG allocation_size;
    struct {
        ULONGLONG offset;
        ULONGLONG pitch;
    } planes[4];
} VIOGPU_RESOURCE_SHARED_TEXTURE_OPTIONS;
#pragma pack()

// vgpu: VIOGPU_RESOURCE_TYPE_SHARED with create_ctx_id == VIOGPU_SHARED_IMPORT_CTX
// adopts an existing host resource instead of creating one from a pending
// blob: blob_id carries its res_id (the exporter's Venus allocation, which
// owns it).  Keeps the shared-texture scanout/primary handling; the KMD
// mints no id and never destroys the resource.  modifier carries the
// exporter's global D3DKMT share handle for opening UMDs.
#define VIOGPU_SHARED_IMPORT_CTX 0xFFFFFFFFu

#define VIOGPU_RESOURCE_TYPE_3D     0
#define VIOGPU_RESOURCE_TYPE_BLOB   1
#define VIOGPU_RESOURCE_TYPE_IMPORT 2
#define VIOGPU_RESOURCE_TYPE_SHARED 3
#pragma pack(1)
typedef struct _VIOGPU_CREATE_ALLOCATION_EXCHANGE
{
    ULONG Type;
    union {
        VIOGPU_RESOURCE_3D_OPTIONS Options3D;
        VIOGPU_RESOURCE_BLOB_OPTIONS OptionsBlob;
        VIOGPU_RESOURCE_IMPORT_OPTIONS OptionsImport;
        VIOGPU_RESOURCE_SHARED_TEXTURE_OPTIONS OptionsShared;
    };
    ULONGLONG Size;
} VIOGPU_CREATE_ALLOCATION_EXCHANGE;
#pragma pack()

// Allocation private data extended with a KMD lookup cookie.  dxgkrnl stores
// the create-time private data with the allocation and replays the SAME bytes
// at every DxgkDdiOpenAllocation, which makes it the only cross-process-stable
// way to find the driver object once DxgkCbGetHandleData returns NULL and
// neither the create->open pairing (in-create opens only) nor the KMT-handle
// map (seeded at first open) can see the allocation.  Presence is signalled by
// size: KMD-authored standard allocations report sizeof(EX), UMD allocations
// keep sizeof(VIOGPU_CREATE_ALLOCATION_EXCHANGE) and are unaffected.
#pragma pack(1)
typedef struct _VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX
{
    VIOGPU_CREATE_ALLOCATION_EXCHANGE Base;
    ULONGLONG LookupCookie; // nonzero => recorded in the adapter cookie map
} VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX;

/* The source allocation must already be open in the caller's process. */
typedef struct _VIOGPU_CREATE_ALLOCATION_ALIAS
{
    VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX Base;
    ULONGLONG SourceCookie;
} VIOGPU_CREATE_ALLOCATION_ALIAS;

#define VIOGPU_ALLOCATION_FLAG_KMD_CPU_MAP 0x0001
typedef struct _VIOGPU_CREATE_ALLOCATION_EXCHANGE_FLAGS
{
    VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX Base;
    ULONG Flags;
} VIOGPU_CREATE_ALLOCATION_EXCHANGE_FLAGS;
#pragma pack()

// Cross-process lookup key for TYPE_SHARED allocations (KMD-internal): the
// UMD-authored exchange carries no trailing cookie, but (create_ctx_id,
// blob_id) is unique among live shared textures -- the pending blob is
// staged per transport context under a per-context-monotonic blob_id.
// Bit 62 namespaces these away from KMD-minted EX cookies (bit 63).
static __inline ULONGLONG VioGpuSharedTexCookie(ULONG create_ctx_id, ULONGLONG blob_id)
{
    return (1ULL << 62) | ((ULONGLONG)create_ctx_id << 44) | (blob_id & ((1ULL << 44) - 1));
}

// ================= BLIT

#pragma pack(1)
struct _VIOGPU_BLIT_PRESENT
{
    struct {
        VIOGPU_UM_PTR resource; // UMD-private, opaque to the KMD (round-tripped)
        RECT rect;
    } src;
    struct {
        VIOGPU_CREATE_ALLOCATION_EXCHANGE alloc;
        VIOGPU_RES_INFO_REQ res_info;
        RECT rect;
    } dst;
};
#pragma pack()

// ================= COMMAND BUFFER
#define VIOGPU_CMD_NOP                0x0
#define VIOGPU_CMD_SUBMIT             0x1 // Submit Command to virgl
#define VIOGPU_CMD_TRANSFER_TO_HOST   0x2 // Transfer resource to host
#define VIOGPU_CMD_TRANSFER_FROM_HOST 0x3 // Transfer resource to host
#define VIOGPU_CMD_MAP_BLOB           0x4 // Map blob resource
#define VIOGPU_CMD_UNMAP_BLOB         0x5 // Unmap blob resource
#define VIOGPU_CMD_UNMAP_BLOB_BY_ID   0x7 // Unmap blob host mapping by res_id
                                          // (payload: UINT res_id[]).  Drops the host
                                          // mapping over a segment range VidMm is
                                          // freeing, which would otherwise poison
                                          // whatever blob reuses the range next.
#define VIOGPU_CMD_MAP_BLOB_BY_ID     0x8 // Map blob by res_id (virtual contexts carry no allocation list)
#define VIOGPU_CMD_GATE               0x9 // Hold DMA completion until the VIOGPU_ARM_GATE
                                          // token (ULONGLONG body) fires -- KMD-internal,
                                          // never reaches virtio
#define VIOGPU_CMD_CPU_BLT           0xB // KMD-authored: run a staged VIOGPU_BLT_ASYNC copy (body: ULONGLONG job id)
#define VIOGPU_CMD_PRESENT_WAIT       0xA // Hold DMA completion until the present-fence
                                          // token (ULONGLONG body) retires -- built BY the
                                          // KMD for packet-gated flip presents
                                          // (VIOGPU_PRESENT_GATE_HINT); never reaches
                                          // virtio and never authored by the UMD
#define VIOGPU_CMD_BLT_CPU_COPY       0xC // KMD-authored: CPU copy of a blt present from the packet's
                                          // source to its destination allocation (body:
                                          // VIOGPU_BLT_CPU_COPY_CMD); the KMD may hold it until
                                          // DWM's next frame boundary; never reaches virtio
#define VIOGPU_CMD_RING_FENCE        0xD

#define VIOGPU_BLT_CPU_COPY_MAX_RECTS 32
typedef struct _VIOGPU_BLT_CPU_COPY_CMD
{
    INT dx; // source = destination + (dx, dy)
    INT dy;
    UINT count;
    UINT reserved;
    RECT rects[VIOGPU_BLT_CPU_COPY_MAX_RECTS]; // destination rects; only `count` are sent
} VIOGPU_BLT_CPU_COPY_CMD;

// Per-submission DMA private data.  The KMD's build-phase DDIs and the D3D12
// DDI's SubmitCommandCb (virtual contexts) both carry the command `body` by
// value here: GPU VAs are not CPU-mappable.  `magic` identifies the layout,
// not the author.
#define VIOGPU_DMA_PRIV_MAGIC 0x56503244u /* 'VP2D' */
#define VIOGPU_DMA_PRIV_BODY_MAX 1024u
typedef struct _VIOGPU_DMA_PRIVATE
{
    ULONGLONG cmdRaw; /* KMD-owned slot, user mode leaves it 0.  Must stay
                       * first (a paging buffer's private data may hold only
                       * this slot); ULONGLONG keeps the layout identical
                       * for a 32-bit UMD */
    ULONG magic;
    ULONG bodySize;
    UCHAR body[VIOGPU_DMA_PRIV_BODY_MAX];
} VIOGPU_DMA_PRIVATE;

// #define VIOGPU_EXECBUF_FENCE_FD_IN  0x01
// #define VIOGPU_EXECBUF_FENCE_FD_OUT 0x02
#define VIOGPU_EXECBUF_RING_IDX     0x04
#define VIOGPU_EXECBUF_GATE_PROBE   0x80000000u
#define VIOGPU_EXECBUF_VIRGL        0x08
// #define VIOGPU_EXECBUF_FLAGS        (VIOGPU_EXECBUF_FENCE_FD_IN | VIOGPU_EXECBUF_FENCE_FD_OUT | VIOGPU_EXECBUF_RING_IDX)

#pragma pack(1)
typedef struct _VIOGPU_COMMAND_HDR
{
    UINT type;
    UINT size;
    UINT flags;
    UINT ring_idx;
} VIOGPU_COMMAND_HDR;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_TRANSFER_CMD
{
    ULONG res_id;

    VIOGPU_BOX box;

    ULONGLONG offset;
    ULONG level;
    ULONG stride;
    ULONG layer_stride;
} VIOGPU_TRANSFER_CMD;
#pragma pack()

#pragma pack(1)
typedef struct _VIOGPU_BEGIN_UM_BLIT_CMD
{
    RECT src, dst;
} VIOGPU_BEGIN_UM_BLIT_CMD;
#pragma pack()

#define BASE_NAMED_OBJECTS    L"\\BaseNamedObjects\\"
#define GLOBAL_OBJECTS        L"Global\\"
#define RESOLUTION_EVENT_NAME L"VioGpuResolutionEvent"
