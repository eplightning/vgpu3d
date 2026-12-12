#include "baseobj.h"
#include "bitops.h"
#include "viogpum.h"
#include "viogpu_allocation.h"
#include "viogpu_adapter.h"
#include "virgl_hw.h"

// ntifs.h declarations (exported by ntoskrnl), not pulled in by the WDDM headers.
extern "C" NTKERNELAPI PEPROCESS IoThreadToProcess(_In_ PETHREAD Thread);
extern "C" NTSYSAPI NTSTATUS NTAPI ZwAllocateVirtualMemory(_In_ HANDLE ProcessHandle, _Inout_ PVOID *BaseAddress,
                                                          _In_ ULONG_PTR ZeroBits, _Inout_ PSIZE_T RegionSize,
                                                          _In_ ULONG AllocationType, _In_ ULONG Protect);

// KeStackAttachProcess / KAPC_STATE are declared only in ntifs.h, which
// cannot coexist with the ntddk.h this display miniport already pulls.
// Declare the ABI-stable prototypes locally (the import is matched by
// name and the pointer arguments are size-identical).  VIOGPU_KAPC_STATE
// mirrors the frozen KAPC_STATE layout with slack so KeStackAttachProcess
// never writes past its storage.
extern "C" {
typedef struct _VIOGPU_KAPC_STATE
{
    LIST_ENTRY ApcListHead[2];
    PVOID Process;
    UCHAR InProgressFlags;
    BOOLEAN KernelApcPending;
    BOOLEAN UserApcPendingAll;
    UCHAR Reserved[16];
} VIOGPU_KAPC_STATE;
NTKERNELAPI VOID KeStackAttachProcess(PEPROCESS Process, VIOGPU_KAPC_STATE *ApcState);
NTKERNELAPI VOID KeUnstackDetachProcess(VIOGPU_KAPC_STATE *ApcState);
}

void VioGpuAllocation::InitCommon(VioGpuAdapter *adapter)
{
    m_adapter = adapter;

    m_pMDL = NULL;
    m_pageCount = 0;
    m_pageOffset = 0;
    m_BackingAttached = FALSE;
    m_DxPhysicalAddress = 0;

    ExInitializeFastMutex(&m_Lock);

    m_refCount = 1;
    m_deferReleaseItem = IoAllocateWorkItem(m_adapter->GetPhysicalDevice());
    m_deferReleaseCount = 0;
    m_deferReleaseQueued = 0;
    KeInitializeDpc(&m_deferReleaseDpc, VioGpuAllocation::DeferredReleaseDpc, this);
}

VioGpuAllocation::VioGpuAllocation(VioGpuAdapter *adapter, VIOGPU_RESOURCE_BLOB_OPTIONS *options, ULONGLONG size)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s BLOB\n", __FUNCTION__));

    InitCommon(adapter);
    // A residency-only blob names no host resource: minting a res_id would
    // burn the id space at one id per D3D12 resource and then unref an id the
    // host never created.  Born "Created" so Open() never issues
    // RESOURCE_CREATE_BLOB either.
    const BOOLEAN residencyOnly =
        !!(options->blob_flags & VIOGPU_BLOB_FLAG_RESIDENCY_ONLY);
    m_Id = residencyOnly ? 0 : m_adapter->resourceIdr.GetId();
    m_IsImport = FALSE;
    m_IsPrimary = FALSE;
    m_IsShared = FALSE;
    memcpy(&m_Blob.Options, options, sizeof(*options));
    RtlZeroMemory(&m_Blob.Info, sizeof(m_Blob.Info));
    // TODO: find a way to make valid
    // Probably via escape or something
    m_Blob.InfoValid = FALSE;
    m_Blob.Created = residencyOnly ? TRUE : FALSE;
    m_Size = size;
    m_IsBlob = TRUE;
    m_Blob.Mapped = FALSE;

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s res_id=%d blob_id=%lld\n", __FUNCTION__, m_Id, m_Blob.Options.blob_id));
}

VioGpuAllocation::VioGpuAllocation(VioGpuAdapter *adapter, VIOGPU_RESOURCE_3D_OPTIONS *options, ULONGLONG size)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s 3D\n", __FUNCTION__));

    InitCommon(adapter);
    m_Id = m_adapter->resourceIdr.GetId();
    m_IsImport = FALSE;
    m_IsPrimary = FALSE;
    m_IsShared = FALSE;
    memcpy(&m_3dOptions, options, sizeof(*options));
    m_Size = size;
    m_IsBlob = FALSE;

    // m_adapter->ctrlQueue.CreateResource(m_Id, m_options.format, m_options.width, m_options.height);
    m_adapter->ctrlQueue.CreateResource3D(m_Id, options);

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s res_id=%d 3D\n", __FUNCTION__, m_Id));
    if (options->flags & VIRGL_RESOURCE_FLAG_MAP_COHERENT)
        DbgPrint(TRACE_LEVEL_VERBOSE, ("vgpu: 3D coherent res_id=%d %ux%u fmt=%u bind=0x%x\n", m_Id,
                                       options->width, options->height, options->format, options->bind));
}

VioGpuAllocation::VioGpuAllocation(VioGpuAdapter *adapter, VIOGPU_RESOURCE_IMPORT_OPTIONS *options, ULONGLONG size)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s IMPORT res_id=%d\n", __FUNCTION__, options->res_id));

    InitCommon(adapter);
    // Adopt the existing host res_id; do NOT mint one. The owning allocation
    // (another process's shared-texture blob) created the resource on its
    // context and owns the id's lifetime.
    m_Id = options->res_id;
    m_IsImport = TRUE;
    m_IsPrimary = FALSE;
    m_IsShared = FALSE;

    // Behave as a host-backed HOST3D blob so DxgkCreateAllocation's segment
    // selection treats it exactly like the dmabuf it aliases.
    RtlZeroMemory(&m_Blob.Options, sizeof(m_Blob.Options));
    m_Blob.Options.blob_mem = VIOGPU_BLOB_MEM_HOST3D;
    RtlZeroMemory(&m_Blob.Info, sizeof(m_Blob.Info));
    m_Blob.MapOffset = 0;
    m_Blob.InfoValid = FALSE;
    // The host resource already exists (created on the owning context), so
    // Open() must not re-issue RESOURCE_CREATE_BLOB.
    m_Blob.Created = TRUE;
    m_Blob.Mapped = FALSE;
    m_Size = size;
    m_IsBlob = TRUE;

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s IMPORT res_id=%d size=%lld\n", __FUNCTION__, m_Id, size));
}

VioGpuAllocation::VioGpuAllocation(VioGpuAdapter *adapter, VIOGPU_RESOURCE_SHARED_TEXTURE_OPTIONS *options, ULONGLONG size)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s SHARED blob_id=0x%llx %dx%d primary=%d modifier=0x%llx\n", __FUNCTION__,
                                   options->blob_id, options->width, options->height,
                                   options->primary, options->modifier));

    InitCommon(adapter);
    // Blob-backed shared texture: mint the res_id now; the host binding
    // (RESOURCE_CREATE_BLOB on the UMD's transport context, which staged
    // the pending dmabuf export under blob_id) happens when the creating
    // device opens the allocation.
    // vgpu: adopt an existing res_id (see VIOGPU_SHARED_IMPORT_CTX): no id is
    // minted, no RESOURCE_CREATE_BLOB issued, no DestroyResource at teardown.
    const BOOL adopt = options->create_ctx_id == VIOGPU_SHARED_IMPORT_CTX;
    m_Id = adopt ? (UINT)options->blob_id : m_adapter->resourceIdr.GetId();
    m_IsImport = adopt;
    m_IsPrimary = !!options->primary;
    m_IsShared = TRUE;
    m_SharedWidth = options->width;
    m_SharedHeight = options->height;
    m_SharedFormat = options->format;
    // Adopted allocations carry a KMT handle in the shared exchange.
    // It has no meaning as a DRM modifier in the kernel blit command.
    if (!adopt)
        m_BlobModifier = options->modifier;
    m_CreateCtxId = adopt ? 0 : options->create_ctx_id;
    m_IsBlob = TRUE;
    RtlZeroMemory(&m_Blob.Options, sizeof(m_Blob.Options));
    m_Blob.Options.blob_mem = VIOGPU_BLOB_MEM_HOST3D;
    m_Blob.Options.blob_flags = VIOGPU_BLOB_FLAG_USE_SHAREABLE;
    m_Blob.Options.blob_id = options->blob_id;
    m_Blob.Info = options->ScanoutInfo;
    m_Blob.InfoValid = options->ScanoutInfo.width != 0;
    m_Blob.MapOffset = 0;
    m_Blob.Created = adopt;
    m_Blob.Mapped = FALSE;
    m_Size = size;

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s SHARED res_id=%d blob_id=0x%llx size=%lld\n", __FUNCTION__,
                                   m_Id, options->blob_id, size));
}

static BOOLEAN IsLinear32BppVirtioFormat(ULONG format)
{
    switch (format)
    {
        case VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM:
        case VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM:
        case VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM:
        case VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM:
        case VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM:
        case VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM:
        case VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM:
        case VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM:
            return TRUE;
        default:
            return FALSE;
    }
}

BOOLEAN VioGpuAllocation::GetTransferLayout(LONG x, LONG y, ULONG *pStride, ULONGLONG *pOffset) const
{
    ULONG format;
    ULONG width;
    ULONG height;
    ULONG stride;
    ULONGLONG planeOffset;
    ULONG pixelBytes = 4;

    if (!pStride || !pOffset || x < 0 || y < 0)
        return FALSE;

    if (m_IsBlob)
    {
        if (!m_Blob.InfoValid)
            return FALSE;

        format = m_Blob.Info.format;
        width = m_Blob.Info.width;
        height = m_Blob.Info.height;
        stride = m_Blob.Info.strides[0];
        planeOffset = m_Blob.Info.offsets[0];
    }
    else
    {
        format = m_3dOptions.format;
        width = m_3dOptions.width;
        height = m_3dOptions.height;
        planeOffset = 0;

        const bool gdiAlpha = m_StandardAllocationType == D3DKMDT_STANDARDALLOCATION_GDISURFACE &&
                              format == VIRTIO_GPU_FORMAT_A8_UNORM;
        pixelBytes = gdiAlpha ? 1 : 4;
        ULONGLONG rowBytes = gdiAlpha ? (((ULONGLONG)width + 3) & ~3ULL) : (ULONGLONG)width * pixelBytes;
        if (rowBytes > MAXULONG)
            return FALSE;
        stride = (ULONG)rowBytes;
    }

    if ((pixelBytes == 4 && !IsLinear32BppVirtioFormat(format)) || !width || !height ||
        (ULONG)x > width || (ULONG)y > height ||
        stride < (ULONGLONG)width * pixelBytes)
        return FALSE;

    ULONGLONG offset = planeOffset + (ULONGLONG)(ULONG)y * stride + (ULONGLONG)(ULONG)x * pixelBytes;
    if (offset < planeOffset || (m_Size && offset > m_Size))
        return FALSE;

    *pStride = stride;
    *pOffset = offset;
    return TRUE;
}

void VioGpuAllocation::AddRef()
{
    InterlockedIncrement(&m_refCount);
}

BOOLEAN VioGpuAllocation::TryAddRef()
{
    for (;;)
    {
        LONG count = m_refCount;
        if (count <= 0)
        {
            return FALSE;
        }
        if (InterlockedCompareExchange(&m_refCount, count + 1, count) == count)
        {
            return TRUE;
        }
    }
}

void VioGpuAllocation::Release()
{
    LONG newCount = InterlockedDecrement(&m_refCount);
    if (newCount < 0)
    {
        // Underflow indicates double-Release somewhere. ASSERT trips
        // in DBG; in retail, leak the object rather than free freed
        // memory.
        DbgPrint(TRACE_LEVEL_ERROR,
                 ("%s refcount underflow alloc=%p count=%d\n",
                  __FUNCTION__, this, newCount));
        ASSERT(newCount >= 0);
        return;
    }
    if (newCount == 0)
    {
        delete this;
    }
}

// Requires IRQL <= DISPATCH_LEVEL. Only the caller that flips
// m_deferReleaseQueued gets to queue the single pre-allocated work item;
// the rest coalesce onto it through m_deferReleaseCount.
void VioGpuAllocation::QueueDeferredReleaseWorkItem()
{
    if (InterlockedCompareExchange(&m_deferReleaseQueued, 1, 0) == 0)
    {
        IoQueueWorkItem(m_deferReleaseItem,
                        VioGpuAllocation::DeferredReleaseWorker,
                        DelayedWorkQueue,
                        this);
    }
}

VOID NTAPI VioGpuAllocation::DeferredReleaseDpc(_KDPC *Dpc, PVOID Context, PVOID Arg1, PVOID Arg2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);

    reinterpret_cast<VioGpuAllocation *>(Context)->QueueDeferredReleaseWorkItem();
}

void VioGpuAllocation::ReleaseDeferred()
{
    // The destructor tears down LinkedList<VioGpuDeviceAllocation>, whose
    // entries' dtor is PAGED_CODE(). A Release that drops the last ref
    // from a DPC (or higher) would trip that contract, so at raised IRQL the
    // Release is punted to a work item that runs at PASSIVE_LEVEL.
    //
    // IoQueueWorkItem is itself only callable at IRQL <= DISPATCH_LEVEL, and
    // this function is reached above that: with FlipOnVSyncMmIo,
    // dxgmms1!VidSchiExecuteMmIoFlipAtISR invokes DdiSetVidPnSourceAddress
    // through KeSynchronizeExecution, i.e. at DIRQL holding the interrupt spin
    // lock. Queuing a work item from there deadlocks the machine in
    // nt!KiExitDispatcher -> HalpInterruptSendIpi ->
    // nt!KxWaitForSpinLockAndAcquire, and every other VidSch caller then piles
    // up behind the lock that is never released. A DPC may be queued from any
    // IRQL and runs at DISPATCH_LEVEL, so above DISPATCH_LEVEL hop through one
    // and let it queue the work item.
    if (!m_deferReleaseItem)
    {
        Release();
        return;
    }

    KIRQL irql = KeGetCurrentIrql();
    if (irql < DISPATCH_LEVEL)
    {
        Release();
        return;
    }

    InterlockedIncrement(&m_deferReleaseCount);

    if (irql > DISPATCH_LEVEL)
    {
        // KeInsertQueueDpc returning FALSE just means the DPC is already
        // queued; that pending DPC will drain the count we just bumped.
        KeInsertQueueDpc(&m_deferReleaseDpc, NULL, NULL);
    }
    else
    {
        QueueDeferredReleaseWorkItem();
    }
}

VOID NTAPI VioGpuAllocation::DeferredReleaseWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    VioGpuAllocation *alloc = reinterpret_cast<VioGpuAllocation *>(Context);

    // Claim the pending count before re-arming, never the other way round: a
    // ReleaseDeferred that bumps the count after the re-arm would queue a
    // second work item, and this one could meanwhile drop that reference and
    // destroy `alloc` out from under it. A count bumped in the window between
    // the two exchanges found the queue flag still set and so did not re-arm
    // itself; pick it up here.
    LONG pending = InterlockedExchange(&alloc->m_deferReleaseCount, 0);
    InterlockedExchange(&alloc->m_deferReleaseQueued, 0);
    if (alloc->m_deferReleaseCount != 0)
    {
        alloc->QueueDeferredReleaseWorkItem();
    }

    // `pending` is at least 1, so `alloc` is live for everything above; the
    // Releases below may free it, so touch no member past this point.
    while (pending-- > 0)
    {
        alloc->Release();
    }
}

void NotifyResourceDestroyed(void *ctx, void *cmd, void *)
{
    VioGpuIdr *resIdr = reinterpret_cast<VioGpuIdr *>(ctx);
    PGPU_RES_UNREF unref_cmd = reinterpret_cast<PGPU_RES_UNREF>(cmd);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--> %s freeing res_id=%d\n", __FUNCTION__, unref_cmd->resource_id));
    resIdr->PutId(unref_cmd->resource_id);
}

VioGpuAllocation::~VioGpuAllocation(void)
{
    // m_DeviceAllocations.clear() invokes ~VioGpuDeviceAllocation, which is
    // PAGED_CODE(). Any caller that drops the last ref from IRQL >=
    // DISPATCH_LEVEL must funnel through ReleaseDeferred so the destructor
    // lands here at PASSIVE_LEVEL.
    PAGED_CODE();

    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s res_id=%d IsBlob=%d alloc=%p size=%zu\n", __FUNCTION__, m_Id, m_IsBlob, this, m_DeviceAllocations.size()));

    if (m_BltProvenance.AllocationId)
    {
        const ULONGLONG now = KeQueryPerformanceCounter(NULL).QuadPart;
        m_BltProvenance.DestroyQpc = now;
        if (m_BltProvenance.BackingPages && !m_BltProvenance.BackingEndQpc)
            m_BltProvenance.BackingEndQpc = now;
        m_adapter->PublishBltProvenance(m_BltProvenance, m_BltBackingHash);
    }

    // A pending deferred release always holds a reference, so the DPC cannot
    // normally still be queued here; dequeue it anyway rather than leave a
    // callback pointing at freed memory.
    KeRemoveQueueDpc(&m_deferReleaseDpc);
    VioGpuBltShadow::Free(m_BltShadow);
    if (m_BarBltCompletion)
    {
        KeSetEvent(m_BarBltCompletion, IO_NO_INCREMENT, FALSE);
        ObDereferenceObject(m_BarBltCompletion);
    }
    // Drop any stale pending-create entry (created but never opened) and
    // any KMT-map bindings a dead process left behind.
    m_adapter->PendingCreateRemove(this);
    m_adapter->KmtMapRemoveByAllocation(this);
    m_adapter->CookieMapRemoveByAllocation(this);

    // Tear down the KMD-owned shmem mappings (WDDM2).  A user VA must be
    // unmapped in the process it was mapped into before the BAR window is
    // recycled below, or the next blob placed there is aliased by a stale
    // mapping in that process.  A shared blob is legitimately RES_INFO'd
    // from several still-live processes (e.g. DWM), so this cannot assume
    // only the current process holds a mapping.
    // VidMm can destroy allocations before the adapter stop callback. An
    // outstanding view reference means user mode has not released the address.
    for (KmdShmemMapping *m = m_KmdShmem.Maps; m != NULL;)
    {
        KmdShmemMapping *next = m->Next;
        if (m->UserVa != NULL)
        {
            const BOOLEAN own = m->Process == PsGetCurrentProcess();
            if (own || PsGetProcessExitStatus(m->Process) == STATUS_PENDING)
            {
                // A live process's mapping: unmap in its context.
                VIOGPU_KAPC_STATE apc;
                if (!own)
                {
                    KeStackAttachProcess(m->Process, &apc);
                }
                MmUnmapLockedPages(m->UserVa, m->Mdl);
                if (m->References != 0 || m->Epoch != m_adapter->BarViewEpoch())
                {
                    PVOID base = m->UserVa;
                    SIZE_T size = MmGetMdlByteCount(m->Mdl);
                    NTSTATUS status = ZwAllocateVirtualMemory(ZwCurrentProcess(), &base, 0, &size, MEM_RESERVE,
                                                              PAGE_NOACCESS);
                    if (!NT_SUCCESS(status))
                    {
                        DbgPrint(TRACE_LEVEL_WARNING,
                                 ("%s res_id=%d could not reserve the dead view: 0x%x\n", __FUNCTION__, m_Id, status));
                    }
                }
                if (!own)
                {
                    KeUnstackDetachProcess(&apc);
                }
            }
            // else: the process exited; the OS already reclaimed its user VAs.
        }
        // No MmUnlockPages: the PFN array was hand-built over the BAR
        // range (nothing was probe-locked).
        IoFreeMdl(m->Mdl);
        ObDereferenceObject(m->Process);
        ExFreePoolWithTag(m, VIOGPUTAG);
        m = next;
    }
    m_KmdShmem.Maps = NULL;

    if (m_deferReleaseItem)
    {
        IoFreeWorkItem(m_deferReleaseItem);
        m_deferReleaseItem = NULL;
    }

    DropCpuMappingLocked();
    if (m_GpummuPages != NULL)
    {
        // No DetachBacking here: the DestroyResource below unrefs the host
        // resource, which drops its backing with it.
        delete[] m_GpummuPages;
        m_GpummuPages = NULL;
    }

    m_DeviceAllocations.clear();

    if (m_IsBlob && m_Blob.Mapped)
    {
        // Orphaned mapping (process died without the UMD unmap).  The host
        // would tear the mapping down on the RESOURCE_UNREF below by
        // deferring the unref until the mapping is gone, but QEMU's device
        // reset gives up while such a deferred blob destroy is pending
        // (virtio_gpu_virgl_reset() returns false and the renderer is never
        // re-initialised: every later context create fails until QEMU
        // restarts).  Unmap explicitly so the unref finds nothing mapped.
        DbgPrint(TRACE_LEVEL_WARNING,
                 ("---> %s res_id=%d still-mapped blob at destroy: unmapping first\n",
                  __FUNCTION__, m_Id));
        if (m_Id != 0 && !m_IsImport)
        {
            m_adapter->ctrlQueue.ResourceUnmapBlob(m_Id, m_CreateCtxId, NULL, NULL);
        }
        m_Blob.Mapped = FALSE;
    }

    if (m_IsImport)
    {
        // The adopted res_id is owned by another allocation (the transport
        // device's swapchain claim). RES_UNREF + PutId here would free a host
        // resource that is still referenced and double-free the id; the owning
        // allocation's destructor performs the single destroy. m_DeviceAllocations
        // was already cleared above, detaching the id from this device's context.
        DbgPrint(TRACE_LEVEL_VERBOSE, ("<--> %s IMPORT res_id=%d: skip DestroyResource (not owner)\n", __FUNCTION__, m_Id));
    }
    else if (m_Id == 0)
    {
        // Residency-only blob: no res_id was minted and no host resource was
        // created, so RESOURCE_UNREF would be rejected INVALID_RESOURCE_ID
        // once per resource.
    }
    else
    {
        m_adapter->ctrlQueue.DestroyResource(m_Id, NotifyResourceDestroyed, &m_adapter->resourceIdr);
        // m_adapter->resourceIdr.PutId(m_Id);
    }

    // Release the BAR window LAST, after the command that drops the host
    // mapping is queued.  ShmemAlloc hands a freed window straight back out,
    // so the next blob placed there is MAP_BLOB'd immediately, and that map
    // must reach the host after this resource's mapping is gone or QEMU holds
    // two subregions at one hostmem offset.  The control queue is FIFO and
    // QueueBuffer adds to it synchronously, so queueing order is host
    // ordering: freeing after DestroyResource, whose RESOURCE_UNREF detaches
    // the subregion, holds on every path -- including the orphaned-mapping arm
    // above, which sends no UNMAP_BLOB.  The IMPORT arm queues no UNREF but
    // never owns a window either: its blob_flags carry no USE_MAPPABLE, so
    // IsMappable() is false and EscapeResourceInfo never places one.
    if (m_KmdShmem.Placed)
    {
        m_adapter->ShmemFree(m_Blob.MapOffset, m_KmdShmem.MapSize);
        m_KmdShmem.Placed = FALSE;
    }

    if (m_AliasSource != NULL)
        m_AliasSource->Release();

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s\n", __FUNCTION__));
}

_IRQL_requires_max_(APC_LEVEL) VOID VioGpuAllocation::Lock()
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s\n", __FUNCTION__));
    ExAcquireFastMutex(&m_Lock);
}

_IRQL_requires_max_(APC_LEVEL) VOID VioGpuAllocation::Unlock()
{
    ExReleaseFastMutex(&m_Lock);
}

BOOLEAN VioGpuAllocation::AttachBacking(MDL *pMDL, size_t pageCount, size_t pageOffset)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s res_id=%d, IsBlob=%d\n", __FUNCTION__, m_Id, m_IsBlob));

    auto lock_guard = LockGuard();

    if (m_Id == 0)
    {
        // Residency-only blob: no host resource to attach pages to.  Record
        // the MDL so DetachBacking stays symmetric.
        m_pMDL = pMDL;
        m_pageCount = pageCount;
        m_pageOffset = pageOffset;
        m_BackingAttached = TRUE;
        return TRUE;
    }

    m_pMDL = pMDL;
    m_pageCount = pageCount;
    m_pageOffset = pageOffset;

    GPU_MEM_ENTRY *ents = new (NonPagedPoolNx) GPU_MEM_ENTRY[pageCount];
    if (ents == NULL)
    {
        DbgPrint(TRACE_LEVEL_ERROR,
                 ("<--- %s res_id=%d cannot allocate %zu backing entries\n", __FUNCTION__, m_Id, pageCount));
        return FALSE;
    }

    for (UINT i = 0; i < pageCount; i++)
    {
        // PFN_NUMBER is 32-bit on i386, so widen before shifting -- otherwise
        // any page above the 4GiB line wraps and we hand the host a bogus PA.
        ents[i].addr = (ULONGLONG)MmGetMdlPfnArray(pMDL)[pageOffset + i] << PAGE_SHIFT;
        ents[i].length = PAGE_SIZE;
        ents[i].padding = 0;
    }

    NoteBltBackingLocked(ents, (UINT)pageCount);
    m_adapter->ctrlQueue.AttachBacking(m_Id, ents, (UINT)pageCount);
    m_BackingAttached = TRUE;
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s\n", __FUNCTION__));
    return TRUE;
}

void VioGpuAllocation::DetachBacking()
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s res_id=%d IsBlob=%d\n", __FUNCTION__, m_Id, m_IsBlob));

    auto lock_guard = LockGuard();

    m_pMDL = NULL;
    m_pageCount = 0;
    m_pageOffset = 0;

    // Detaching backing the host never received answers with an error for
    // every allocation whose attach was dropped.
    if (!m_BackingAttached)
    {
        DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s res_id=%d no backing to detach\n", __FUNCTION__, m_Id));
        return;
    }
    m_BackingAttached = FALSE;
    EndBltBackingLocked();

    if (m_Id == 0)
    {
        // Residency-only blob: the attach recorded state only, so there is
        // no host backing to detach.
        DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s residency-only\n", __FUNCTION__));
        return;
    }

    m_adapter->ctrlQueue.DetachBacking(m_Id);
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s\n", __FUNCTION__));
}

void VioGpuAllocation::HandlePageTableUpdate(const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *upt)
{
    PAGED_CODE();

    // Guest backing only makes sense for TYPE_3D resources: every blob
    // variant (guest blob, HOST3D, import, shared texture) either carries its
    // own storage or aliases someone else's.
    if (m_IsBlob)
    {
        return;
    }
    // Only level-0 entries name data pages, and Use64KBPages describes a
    // different array with a 64KB stride -- the driver reports no 64KB page
    // support, so such an update is not ours.
    if (upt->PageTableLevel != 0 || upt->Flags.Use64KBPages || upt->pPageTableEntries == NULL ||
        upt->NumPageTableEntries == 0)
    {
        return;
    }

    auto lock_guard = LockGuard();

    const size_t total = (size_t)((m_Size + PAGE_SIZE - 1) >> PAGE_SHIFT);
    if (total == 0)
    {
        return;
    }
    if (m_GpummuPages == NULL)
    {
        m_GpummuPages = new (NonPagedPoolNx) ULONGLONG[total];
        if (m_GpummuPages == NULL)
        {
            DbgPrint(TRACE_LEVEL_ERROR,
                     ("%s res_id=%d cannot allocate %zu page slots\n", __FUNCTION__, m_Id, total));
            return;
        }
        for (size_t i = 0; i < total; i++)
        {
            m_GpummuPages[i] = GPUMMU_PAGE_UNFILLED;
        }
        m_GpummuFilled = 0;
    }

    // Repeat means the array holds exactly ONE entry replicated across the
    // range; indexing it per iteration would read off the end of an OS-owned
    // allocation.
    const BOOLEAN repeat = upt->Flags.Repeat ? TRUE : FALSE;
    const size_t firstPage = (size_t)(upt->AllocationOffsetInBytes >> PAGE_SHIFT);
    BOOLEAN changedAttached = FALSE;

    for (UINT i = 0; i < upt->NumPageTableEntries; i++)
    {
        const DXGK_PTE *p = &upt->pPageTableEntries[repeat ? 0 : i];
        const size_t page = firstPage + i;
        if (page >= total)
        {
            break;
        }
        // Segment 0 is system memory, and only there is PageAddress a
        // physical page number.  A Zero entry resolves to the zero page and a
        // LargePage covers more than one page -- neither names a byte of
        // backing this driver may hand to the host.
        if (p->Valid && !p->Zero && !p->LargePage && p->Segment == 0)
        {
            const ULONGLONG addr = (ULONGLONG)p->PageAddress << PAGE_SHIFT;
            if (m_GpummuPages[page] == GPUMMU_PAGE_UNFILLED)
            {
                m_GpummuFilled++;
            }
            else if (m_GpummuPages[page] != addr && m_BackingAttached)
            {
                changedAttached = TRUE;
            }
            if (m_GpummuPages[page] != addr)
            {
                DropCpuMappingLocked();
            }
            m_GpummuPages[page] = addr;
        }
        else
        {
            if (m_GpummuPages[page] != GPUMMU_PAGE_UNFILLED)
            {
                DropCpuMappingLocked();
                m_GpummuPages[page] = GPUMMU_PAGE_UNFILLED;
                m_GpummuFilled--;
                if (m_BackingAttached)
                {
                    changedAttached = TRUE;
                }
            }
        }
    }

    // Reconcile the host resource with the new residency state.  Both queue
    // posts are ordered against any in-flight transfer for this resource by
    // the control queue itself.  (ctrlQueue is used directly: AttachBacking/
    // DetachBacking would re-acquire the non-recursive allocation mutex.)
    if (m_BackingAttached && changedAttached)
    {
        m_adapter->ctrlQueue.DetachBacking(m_Id);
        m_BackingAttached = FALSE;
        EndBltBackingLocked();
        DbgPrint(TRACE_LEVEL_VERBOSE,
                 ("%s detach res_id=%d filled=%zu/%zu\n", __FUNCTION__, m_Id, m_GpummuFilled, total));
    }
    if (!m_BackingAttached && m_GpummuFilled == total)
    {
        GPU_MEM_ENTRY *ents = new (NonPagedPoolNx) GPU_MEM_ENTRY[total];
        if (ents == NULL)
        {
            DbgPrint(TRACE_LEVEL_ERROR,
                     ("%s res_id=%d cannot allocate %zu backing entries\n", __FUNCTION__, m_Id, total));
            return;
        }
        for (size_t i = 0; i < total; i++)
        {
            ents[i].addr = m_GpummuPages[i];
            ents[i].length = PAGE_SIZE;
            ents[i].padding = 0;
        }
        NoteBltBackingLocked(ents, (UINT)total);
        m_adapter->ctrlQueue.AttachBacking(m_Id, ents, (UINT)total);
        m_BackingAttached = TRUE;
        DbgPrint(TRACE_LEVEL_VERBOSE, ("%s attach res_id=%d pages=%zu\n", __FUNCTION__, m_Id, total));
    }
}

void VioGpuAllocation::RecordBltProvenance(ULONG role, ULONG openPid)
{
    PAGED_CODE();
    if (!m_BltProvenance.AllocationId)
        return;
    if (role && (InterlockedOr(&m_BltProvenanceRoles, role) & role) == role)
        return;
    auto guard = LockGuard();
    m_BltProvenance.Roles |= role;
    if (openPid)
    {
        if (!m_BltProvenance.FirstOpenPid)
            m_BltProvenance.FirstOpenPid = openPid;
        m_BltProvenance.LastOpenPid = openPid;
        ++m_BltProvenance.OpenCount;
    }
    m_adapter->PublishBltProvenance(m_BltProvenance, m_BltBackingHash);
}

void VioGpuAllocation::NoteBltBackingLocked(const GPU_MEM_ENTRY *entries, UINT count)
{
    if (!m_BltProvenance.AllocationId || m_IsBlob || !count)
        return;

    // Only the generated equivalence tag leaves the kernel.
    ULONGLONG hash = 14695981039346656037ull;
    for (UINT i = 0; i < count; ++i)
        hash = (hash ^ entries[i].addr) * 1099511628211ull;
    m_BltBackingHash = hash;
    m_BltProvenance.BackingPages = count;
    m_BltProvenance.BackingTag = 0;
    m_BltProvenance.BackingQpc = KeQueryPerformanceCounter(NULL).QuadPart;
    m_BltProvenance.BackingEndQpc = 0;
    m_adapter->PublishBltProvenance(m_BltProvenance, m_BltBackingHash);
}

void VioGpuAllocation::EndBltBackingLocked()
{
    if (!m_BltProvenance.BackingPages || m_BltProvenance.BackingEndQpc)
        return;
    m_BltProvenance.BackingEndQpc = KeQueryPerformanceCounter(NULL).QuadPart;
    m_adapter->PublishBltProvenance(m_BltProvenance, m_BltBackingHash);
}

void VioGpuAllocation::DropCpuMappingLocked()
{
    if (m_CpuVa != NULL)
    {
        MmUnmapLockedPages(m_CpuVa, m_CpuMdl);
        m_CpuVa = NULL;
    }
    if (m_CpuMdl != NULL)
    {
        IoFreeMdl(m_CpuMdl);
        m_CpuMdl = NULL;
    }
}

PVOID VioGpuAllocation::CpuMapLocked()
{
    if (m_CpuVa != NULL)
    {
        return m_CpuVa;
    }
    const size_t total = (size_t)((m_Size + PAGE_SIZE - 1) >> PAGE_SHIFT);
    if (m_IsBlob || m_GpummuPages == NULL || total == 0 || m_GpummuFilled != total ||
        total > (MAXULONG >> PAGE_SHIFT))
    {
        return NULL;
    }
    // An MDL describing the resident pages VidMm reported through
    // UPDATE_PAGE_TABLE; VidMm keeps them locked while the allocation is
    // resident, and any change drops this mapping first.
    PMDL mdl = IoAllocateMdl(NULL, (ULONG)(total << PAGE_SHIFT), FALSE, FALSE, NULL);
    if (mdl == NULL)
    {
        return NULL;
    }
    PPFN_NUMBER pfns = MmGetMdlPfnArray(mdl);
    for (size_t i = 0; i < total; i++)
    {
        pfns[i] = (PFN_NUMBER)(m_GpummuPages[i] >> PAGE_SHIFT);
    }
    mdl->MdlFlags |= MDL_PAGES_LOCKED;
    PVOID va = MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL, FALSE,
                                            NormalPagePriority | MdlMappingNoExecute);
    if (va == NULL)
    {
        IoFreeMdl(mdl);
        DbgPrint(TRACE_LEVEL_ERROR, ("%s res_id=%d cannot map %zu pages\n", __FUNCTION__, m_Id, total));
        return NULL;
    }
    m_CpuMdl = mdl;
    m_CpuVa = va;
    return va;
}

// Bound the nonpaged memory held by live allocations and in-flight presents.
static volatile LONG64 g_BltShadowBytes;
static constexpr LONG64 BltShadowLimit = 128 * 1024 * 1024;
static constexpr ULONG BltShadowTag = 'sBgV';

void VioGpuBltShadow::Free(VioGpuBltShadow *shadow)
{
    if (shadow)
    {
        InterlockedAdd64(&g_BltShadowBytes, -(LONG64)shadow->Bytes);
        ExFreePoolWithTag(shadow, BltShadowTag);
    }
}

BOOLEAN VioGpuAllocation::BeginBltShadow()
{
    if (!ReadAcquire(&m_BltShadowNeeded))
    {
        return FALSE;
    }
    // A previous frame may have gone through a flip or failed before Present.
    VioGpuBltShadow::Free((VioGpuBltShadow *)InterlockedExchangePointer((void *volatile *)&m_BltShadow, NULL));
    return TRUE;
}

static BOOLEAN CopyBltShadowFromUser(VioGpuBltShadow *shadow, const UCHAR *pixels,
                                    SIZE_T rowBytes, ULONG pitch, SIZE_T span)
{
    __try
    {
        ProbeForRead(const_cast<UCHAR *>(pixels), span, 1);
        for (LONG y = 0; y < shadow->Height; ++y)
        {
            RtlCopyMemory(shadow->Pixels + (SIZE_T)y * rowBytes, pixels + (SIZE_T)y * pitch, rowBytes);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return FALSE;
    }
    return TRUE;
}

NTSTATUS VioGpuAllocation::PublishBltShadow(const VIOGPU_BLT_SHADOW_REQ &request)
{
    PAGED_CODE();

    if (!ReadAcquire(&m_BltShadowNeeded) || !m_IsBlob || !m_Blob.InfoValid)
    {
        return STATUS_INVALID_PARAMETER;
    }
    const ULONG width = m_Blob.Info.width, height = m_Blob.Info.height;
    const ULONG pitch = request.Pitch;
    if (width != request.Width || height != request.Height ||
        !width || width > LONG_MAX / 4 || !height || height > LONG_MAX)
    {
        return STATUS_INVALID_PARAMETER;
    }
    const SIZE_T rowBytes = (SIZE_T)width * 4;
    const SIZE_T bytes = FIELD_OFFSET(VioGpuBltShadow, Pixels) + rowBytes * height;
    const ULONGLONG span = (ULONGLONG)pitch * (height - 1) + rowBytes;
    if (pitch < rowBytes || bytes > BltShadowLimit / 2 || span > BltShadowLimit)
    {
        return STATUS_INVALID_PARAMETER;
    }
    if (InterlockedAdd64(&g_BltShadowBytes, bytes) > BltShadowLimit)
    {
        InterlockedAdd64(&g_BltShadowBytes, -(LONG64)bytes);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    auto shadow = (VioGpuBltShadow *)ExAllocatePoolUninitialized(NonPagedPoolNx, bytes, BltShadowTag);
    if (!shadow)
    {
        InterlockedAdd64(&g_BltShadowBytes, -(LONG64)bytes);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    // The runtime submits the blit on the same thread as its present list.
    shadow->Thread = PsGetCurrentThreadId();
    shadow->Bytes = bytes;
    shadow->Width = (LONG)width;
    shadow->Height = (LONG)height;
    if (!CopyBltShadowFromUser(shadow, VIOGPU_UM_PTR_AS(const UCHAR *, request.Pixels), rowBytes, pitch, (SIZE_T)span))
    {
        VioGpuBltShadow::Free(shadow);
        return STATUS_INVALID_USER_BUFFER;
    }
    VioGpuBltShadow::Free((VioGpuBltShadow *)InterlockedExchangePointer((void *volatile *)&m_BltShadow, shadow));
    return STATUS_SUCCESS;
}

VioGpuBltShadow *VioGpuAllocation::TakeBltShadow()
{
    PAGED_CODE();

    if (!m_IsBlob || !m_Blob.InfoValid || m_Blob.Info.format != VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM)
    {
        return NULL;
    }
    InterlockedExchange(&m_BltShadowNeeded, 1);
    auto shadow = (VioGpuBltShadow *)InterlockedExchangePointer((void *volatile *)&m_BltShadow, NULL);
    if (shadow && shadow->Thread != PsGetCurrentThreadId())
    {
        VioGpuBltShadow::Free(shadow);
        return NULL;
    }
    return shadow;
}

BOOLEAN VioGpuAllocation::AcceptsCpuBlt() const
{
    const LONG width = (LONG)m_3dOptions.width, height = (LONG)m_3dOptions.height;
    return !m_IsBlob && IsLinear32BppVirtioFormat(m_3dOptions.format) &&
           width > 0 && height > 0 && (ULONGLONG)width * 4 * height <= m_Size;
}

BOOLEAN VioGpuAllocation::CanCpuBltTo(VioGpuAllocation *dst)
{
    PAGED_CODE();

    return dst && dst != this && AcceptsCpuBlt() && dst->AcceptsCpuBlt();
}

static void CopyBltRows(const UCHAR *s, LONG sw, LONG sh, SIZE_T sstride, UCHAR *d, LONG dw, LONG dh,
                        const RECT *rects, UINT count, INT dx, INT dy)
{
    const SIZE_T dstride = (SIZE_T)dw * 4;

    for (UINT i = 0; i < count; i++)
    {
        // Clip to the destination, then to where the source exists.
        LONG x0 = max(rects[i].left, max(0L, (LONG)-dx));
        LONG y0 = max(rects[i].top, max(0L, (LONG)-dy));
        LONG x1 = min(rects[i].right, min(dw, sw - (LONG)dx));
        LONG y1 = min(rects[i].bottom, min(dh, sh - (LONG)dy));
        x0 = max(x0, 0L);
        y0 = max(y0, 0L);
        if (x1 <= x0 || y1 <= y0)
        {
            continue;
        }
        const SIZE_T row = (SIZE_T)(x1 - x0) * 4;
        for (LONG y = y0; y < y1; y++)
        {
            RtlCopyMemory(d + (SIZE_T)y * dstride + (SIZE_T)x0 * 4,
                          s + (SIZE_T)(y + dy) * sstride + (SIZE_T)(x0 + dx) * 4, row);
        }
    }
}

NTSTATUS VioGpuAllocation::RegisterBarBltSource(const VIOGPU_BLT_BAR_SOURCE_REQ &request)
{
    PAGED_CODE();
    auto guard = LockGuard();

    // Only plain host buffers can opt into a packed BGRA8 source.
    const LONG epoch = m_adapter->BarViewEpoch();
    if (!IsHost3dBlob() || IsGuestBlob() || m_IsShared || m_Blob.InfoValid || !IsMappable() ||
        !m_KmdShmem.Placed || !m_Blob.Mapped || m_adapter->BarViewsBlocked() || m_BarBltWidth ||
        !request.Width || !request.Height || request.Width > 4096 || request.Height > 4096 ||
        request.Pitch < request.Width * 4 || ((request.Pitch | request.Offset) & 3))
        return STATUS_INVALID_PARAMETER;

    const ULONGLONG end = (ULONGLONG)request.Offset +
        (ULONGLONG)(request.Height - 1) * request.Pitch + request.Width * 4;
    if (end > m_KmdShmem.MapSize || end > 64 * 1024 * 1024)
        return STATUS_INVALID_BUFFER_SIZE;

    m_BarBltEpoch = epoch;
    m_BarBltOffset = request.Offset;
    m_BarBltPitch = request.Pitch;
    m_BarBltHeight = request.Height;
    InterlockedExchange(&m_BarBltWidth, (LONG)request.Width);
    return STATUS_SUCCESS;
}

NTSTATUS VioGpuAllocation::SetBarBltLease(HANDLE handle, ULONGLONG serial, UINT width, UINT height,
                                         ULONGLONG writeToken)
{
    PAGED_CODE();
    if (!IsBarBltSource() || !serial)
        return STATUS_INVALID_PARAMETER;

    if (handle)
    {
        const auto *storage = m_AliasSource ? m_AliasSource : this;
        if ((width == 0) != (height == 0) ||
            width > (UINT)ReadAcquire(&storage->m_BarBltWidth) || height > storage->m_BarBltHeight ||
            (m_AliasSource && (width > m_SharedWidth || height > m_SharedHeight)))
            return STATUS_INVALID_PARAMETER;

        PKEVENT event = NULL;
        // Resolve the event before taking the fast mutex, which raises IRQL.
        NTSTATUS status = ObReferenceObjectByHandle(handle, EVENT_MODIFY_STATE, *ExEventObjectType,
                                                    UserMode, reinterpret_cast<PVOID *>(&event), NULL);
        if (!NT_SUCCESS(status))
            return status;

        {
            auto lock = LockGuard();
            if (!m_adapter->BarViewsBlocked() && serial > m_BarBltSerial &&
                (m_BarBltLeaseState == BarBltLeaseState::Unmanaged ||
                 m_BarBltLeaseState == BarBltLeaseState::Idle))
            {
                KeClearEvent(event);
                m_BarBltCompletion = event;
                m_BarBltSerial = serial;
                m_BarWriteToken = writeToken;
                m_BarWriteOwner = PsGetCurrentProcessId();
                m_BarLeaseWidth = width;
                m_BarLeaseHeight = height;
                m_BarBltLeaseState = BarBltLeaseState::Armed;
                return STATUS_SUCCESS;
            }
        }
        ObDereferenceObject(event);
        return STATUS_DEVICE_BUSY;
    }

    PKEVENT event;
    {
        auto lock = LockGuard();
        if (serial != m_BarBltSerial || m_BarBltLeaseState != BarBltLeaseState::Armed)
            return STATUS_NOT_FOUND;

        event = m_BarBltCompletion;
        m_BarBltCompletion = NULL;
        m_BarBltLeaseState = BarBltLeaseState::Idle;
        KeSetEvent(event, IO_NO_INCREMENT, FALSE);
    }
    ObDereferenceObject(event);
    return STATUS_SUCCESS;
}

BOOLEAN VioGpuAllocation::ClaimBarBltLease()
{
    PAGED_CODE();
    auto lock = LockGuard();
    if (m_BarBltLeaseState == BarBltLeaseState::Unmanaged)
        return TRUE;
    if (m_BarBltLeaseState != BarBltLeaseState::Armed)
        return FALSE;

    m_BarBltLeaseState = BarBltLeaseState::Claimed;
    return TRUE;
}

void VioGpuAllocation::CompleteBarBltLease()
{
    PAGED_CODE();
    PKEVENT event;
    {
        auto lock = LockGuard();
        if (m_BarBltLeaseState != BarBltLeaseState::Claimed)
            return;

        event = m_BarBltCompletion;
        m_BarBltCompletion = NULL;
        m_BarBltLeaseState = BarBltLeaseState::Idle;
        KeSetEvent(event, IO_NO_INCREMENT, FALSE);
    }
    ObDereferenceObject(event);
}

BOOLEAN VioGpuAllocation::CpuBltBarTo(VioGpuAllocation *dst, const RECT *rects, UINT count, INT dx, INT dy,
                                     UINT width, UINT height)
{
    PAGED_CODE();
    if (m_AliasSource && ReadAcquire(&m_AliasSource->m_BarBltWidth))
        return m_AliasSource->CpuBltBarTo(dst, rects, count, dx, dy,
                                        m_BarLeaseWidth ? m_BarLeaseWidth : m_SharedWidth,
                                        m_BarLeaseHeight ? m_BarLeaseHeight : m_SharedHeight);

    if (!rects || dst == this || !dst->IsCoherent() || dst->IsPrimary() || !dst->AcceptsCpuBlt())
        return FALSE;

    VioGpuAllocation *first = (this < dst) ? this : dst;
    VioGpuAllocation *second = (this < dst) ? dst : this;
    auto firstLock = first->LockGuard();
    auto secondLock = second->LockGuard();
    if (!m_BarBltWidth || !m_KmdShmem.Placed || !m_Blob.Mapped ||
        m_adapter->BarViewsBlocked() || m_BarBltEpoch != m_adapter->BarViewEpoch())
        return FALSE;

    auto *dest = static_cast<UCHAR *>(dst->CpuMapLocked());
    if (!dest)
        return FALSE;

    const UINT activeWidth = width ? min(width, (UINT)m_BarBltWidth)
                                   : m_BarLeaseWidth ? m_BarLeaseWidth : (UINT)m_BarBltWidth;
    const UINT activeHeight = height ? min(height, m_BarBltHeight)
                                     : m_BarLeaseHeight ? m_BarLeaseHeight : m_BarBltHeight;
    const SIZE_T span = m_BarBltOffset + (SIZE_T)(activeHeight - 1) * m_BarBltPitch + activeWidth * 4;
    PHYSICAL_ADDRESS bar;
    bar.QuadPart = m_adapter->GetShmemPA() + m_Blob.MapOffset;
    auto *pixels = static_cast<UCHAR *>(MmMapIoSpace(bar, span, MmCached));
    if (!pixels)
        return FALSE;

    CopyBltRows(pixels + m_BarBltOffset, (LONG)activeWidth, (LONG)activeHeight, m_BarBltPitch,
                dest, (LONG)dst->m_3dOptions.width, (LONG)dst->m_3dOptions.height, rects, count, dx, dy);
    MmUnmapIoSpace(pixels, span);
    return TRUE;
}

BOOLEAN VioGpuAllocation::CpuBltTo(VioGpuAllocation *dst, const RECT *rects, UINT count, INT dx, INT dy)
{
    PAGED_CODE();

    if (rects == NULL || !CanCpuBltTo(dst))
    {
        return FALSE;
    }
    const LONG sw = (LONG)m_3dOptions.width, sh = (LONG)m_3dOptions.height;
    const LONG dw = (LONG)dst->m_3dOptions.width, dh = (LONG)dst->m_3dOptions.height;

    // Lock both in address order so two opposite blts cannot deadlock.
    VioGpuAllocation *first = (this < dst) ? this : dst;
    VioGpuAllocation *second = (this < dst) ? dst : this;
    auto guard1 = first->LockGuard();
    auto guard2 = second->LockGuard();

    UCHAR *s = (UCHAR *)CpuMapLocked();
    UCHAR *d = (UCHAR *)dst->CpuMapLocked();
    if (s == NULL || d == NULL)
    {
        return FALSE;
    }
    CopyBltRows(s, sw, sh, (SIZE_T)sw * 4, d, dw, dh, rects, count, dx, dy);
    return TRUE;
}

BOOLEAN VioGpuAllocation::CpuBltFrom(const VioGpuBltShadow *shadow, const RECT *rects, UINT count, INT dx, INT dy)
{
    PAGED_CODE();

    if (!rects || !AcceptsCpuBlt())
    {
        return FALSE;
    }
    auto guard = LockGuard();
    auto dest = (UCHAR *)CpuMapLocked();
    if (!dest)
    {
        return FALSE;
    }
    CopyBltRows(shadow->Pixels, shadow->Width, shadow->Height, (SIZE_T)shadow->Width * 4,
                dest, (LONG)m_3dOptions.width,
                (LONG)m_3dOptions.height, rects, count, dx, dy);
    return TRUE;
}

VOID VioGpuAllocation::CreateBlob(UINT ctx_id)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s res_id=%d IsBlob=%d\n", __FUNCTION__, m_Id, m_IsBlob));

    auto lock_guard = LockGuard();

    if (IsCreated()) return;

    bool ok = m_adapter->ctrlQueue.CreateResourceBlob(m_Id, ctx_id, &m_Blob.Options, m_Size);
    m_Blob.Created = ok;
}

BOOLEAN VioGpuAllocation::MapBlobLocked(UINT ctx_id, void (*complete_cb)(void *, void *, void *), void *complete_ctx)
{
    if (m_Id == 0)
    {
        return FALSE;
    }
    if (!m_adapter->ctrlQueue.ResourceMapBlob(m_Id, ctx_id, m_Blob.MapOffset, complete_cb, complete_ctx))
    {
        // Nothing was queued, so complete_cb will never fire.  Leaving
        // Mapped set would also make the paired unmap believe there is a
        // host mapping to tear down.
        DbgPrint(TRACE_LEVEL_ERROR, ("%s res_id=%d map not issued\n", __FUNCTION__, m_Id));
        return FALSE;
    }
    m_Blob.Mapped = TRUE;
    return TRUE;
}

// Issue the host map and WAIT for the acknowledgement, so the caller can
// treat the BAR window as backed the moment this returns; the queued
// MapBlobLocked leaves that unknowable.
BOOLEAN VioGpuAllocation::MapBlobSyncLocked(VioGpuDevice *pDevice)
{
    if (m_Id == 0)
    {
        return FALSE;
    }
    UINT ctxId = 0;
    auto pEntry = Find(pDevice);
    if (pEntry != nullptr)
    {
        ctxId = pEntry->value.GetCtxId();
    }
    if (!m_adapter->ctrlQueue.ResourceMapBlobSync(m_Id, ctxId, m_Blob.MapOffset))
    {
        // Nothing is mapped host-side; leaving Mapped clear keeps the
        // paired unmap from believing there is a mapping to tear down.
        DbgPrint(TRACE_LEVEL_ERROR, ("%s res_id=%d sync map failed\n", __FUNCTION__, m_Id));
        return FALSE;
    }
    m_Blob.Mapped = TRUE;
    return TRUE;
}

BOOLEAN VioGpuAllocation::UnmapBlobLocked(UINT ctx_id, void (*complete_cb)(void *, void *, void *), void *complete_ctx)
{
    // The host treats RESOURCE_UNMAP_BLOB as a per-(res_id) operation rather
    // than per-(res_id, ctx_id): the first UNMAP releases the host mapping,
    // any subsequent UNMAP — whether from a cross-context sharer (TYPE_IMPORT
    // adopting the same res_id) or a duplicate Close path — returns
    // INVALID_RESOURCE_ID. Gating on the local Mapped flag matches the host
    // semantics and makes Close idempotent across cross-context sharers.
    // BAR present aliases retain the source allocation after the exporting
    // device closes its handle. Keep its mapping until the final reference.
    if (m_BarBltWidth || !m_Blob.Mapped) return FALSE;
    if (m_Id == 0)
    {
        // Phantom allocations (shared-registry backing) never created a
        // host blob; an UNMAP_BLOB for res_id 0 is the guest-error spam
        // in the QEMU log.  Clear local state and skip the wire op.
        m_Blob.Mapped = FALSE;
        return FALSE;
    }
    if (!m_adapter->ctrlQueue.ResourceUnmapBlob(m_Id, ctx_id, complete_cb, complete_ctx))
    {
        // Nothing was queued, so complete_cb will never fire.  Mapped stays
        // set: the host mapping is still live and a later unmap must retry.
        DbgPrint(TRACE_LEVEL_ERROR, ("%s res_id=%d unmap not issued\n", __FUNCTION__, m_Id));
        return FALSE;
    }
    m_Blob.Mapped = FALSE;
    return TRUE;
}

BOOLEAN VioGpuAllocation::MapBlob(UINT ctx_id, void (*complete_cb)(void *, void *, void *), void *complete_ctx)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s res_id=%d IsBlob=%d\n", __FUNCTION__, m_Id, m_IsBlob));

    if (!m_IsBlob) return FALSE;

    // Already mapped: no host command issued, so complete_cb will not fire --
    // report FALSE so the caller's pending count stays balanced.
    auto lock_guard = LockGuard();
    if (m_Blob.Mapped) return FALSE;
    return MapBlobLocked(ctx_id, complete_cb, complete_ctx);
}

BOOLEAN VioGpuAllocation::UnmapBlob(UINT ctx_id, void (*complete_cb)(void *, void *, void *), void *complete_ctx)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s res_id=%d IsBlob=%d\n", __FUNCTION__, m_Id, m_IsBlob));

    if (!m_IsBlob) return FALSE;

    auto lock_guard = LockGuard();
    if (!m_Blob.Mapped) return FALSE;
    return UnmapBlobLocked(ctx_id, complete_cb, complete_ctx);
}

VioGpuAllocationLockGuard::VioGpuAllocationLockGuard(VioGpuAllocation *allocation) : m_Allocation(allocation)
{
    m_Allocation->Lock();
}

VioGpuAllocationLockGuard::~VioGpuAllocationLockGuard()
{
    m_Allocation->Unlock();
}

PAGED_CODE_SEG_BEGIN

D3DDDIFORMAT VioGpuToD3DDDIColorFormat(virtio_gpu_formats format)
{
    PAGED_CODE();

    switch (format)
    {
        case VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM:
            return D3DDDIFMT_A8R8G8B8;
        case VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM:
            return D3DDDIFMT_X8R8G8B8;
        case VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM:
            return D3DDDIFMT_A8B8G8R8;
        case VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM:
            return D3DDDIFMT_X8B8G8R8;
    }
    DbgPrint(TRACE_LEVEL_ERROR, ("---> %s Unsupported color format %d\n", __FUNCTION__, format));
    return D3DDDIFMT_X8B8G8R8;
}

void VioGpuAllocation::FlushToScreen(UINT scan_id)
{
    PAGED_CODE();

    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s res_id=%d IsBlob=%d\n", __FUNCTION__, m_Id, m_IsBlob));

    if (m_IsBlob) {
        // Snapshot under the allocation lock so a concurrent info update
        // cannot pair a pre-write rect with post-write framebuffer fields
        // in one scanout command.
        VIOGPU_BLOB_INFO info;
        BOOL infoValid;
        {
            auto lock_guard = LockGuard();
            info = m_Blob.Info;
            infoValid = m_Blob.InfoValid;
        }

        DbgPrint(TRACE_LEVEL_INFORMATION, ("---> %s scanout blob res_id=%d valid=%d %dx%d\n", __FUNCTION__, m_Id, infoValid, info.width, info.height));

        // A blob whose info has not been published yet has zero
        // dimensions; the host rejects a degenerate scanout rect, so
        // hold off the scanout until the info lands (the next flip
        // retries with the same resource).
        if (!infoValid || info.width < 16 || info.height < 16) {
            DbgPrint(TRACE_LEVEL_INFORMATION,
                     ("---> %s deferring scanout of blob res_id=%d without valid info\n", __FUNCTION__, m_Id));
            return;
        }

        // vgpu: the UMD delivers frames through VIOGPU_FB_PRESENT instead
        if (m_adapter->m_FbPresentActive)
        {
            return;
        }

        GPU_RECT rect;
        rect.x = 0;
        rect.y = 0;
        rect.width = info.width;
        rect.height = info.height;

        m_adapter->ctrlQueue.SetScanoutBlob(scan_id, m_Id, rect, info);
        // TODO: guard with IsGuest()
        m_adapter->ctrlQueue.ResFlush(m_Id, rect);
    } else {
        DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s scanout 3d res_id=%d %dx%d\n", __FUNCTION__, m_Id, m_3dOptions.width, m_3dOptions.height));
        m_adapter->ctrlQueue.SetScanout(scan_id, m_Id, m_3dOptions.width, m_3dOptions.height, 0, 0);
        m_adapter->ctrlQueue.ResFlush(m_Id, m_3dOptions.width, m_3dOptions.height, 0, 0);
    }

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s res_id=%d\n", __FUNCTION__, m_Id));
}

NTSTATUS VioGpuAllocation::GetStandardAllocationDriverData(DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *pStandardAllocation,
                                                          bool cddProbeEnabled)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_ERROR, ("---> %s type=%d\n", __FUNCTION__, pStandardAllocation->StandardAllocationType));

    const bool gdi = pStandardAllocation->StandardAllocationType == D3DKMDT_STANDARDALLOCATION_GDISURFACE;
    const auto *gdiSurface = gdi ? pStandardAllocation->pCreateGdiSurfaceData : NULL;
    if (gdi)
    {
        if (!cddProbeEnabled || !gdiSurface)
            return STATUS_NOT_SUPPORTED;

        const bool staging = gdiSurface->Type == D3DKMDT_GDISURFACE_STAGING_CPUVISIBLE ||
                             gdiSurface->Type == D3DKMDT_GDISURFACE_STAGING;
        // EXISTINGSYSMEM requires the supplied system pages to back the host resource.
        if (!staging && gdiSurface->Type != D3DKMDT_GDISURFACE_TEXTURE)
            return STATUS_NOT_SUPPORTED;

        constexpr UINT maxTextureSize = 1u << (11 + VIOGPU_CDD_TEXTURE_SHIFT);
        if (!gdiSurface->Width || !gdiSurface->Height || gdiSurface->Width > maxTextureSize ||
            gdiSurface->Height > maxTextureSize)
            return STATUS_INVALID_PARAMETER;

        switch (gdiSurface->Format)
        {
            case D3DDDIFMT_A8R8G8B8:
            case D3DDDIFMT_X8R8G8B8:
            case D3DDDIFMT_A8B8G8R8:
            case D3DDDIFMT_X8B8G8R8:
                break;
            case D3DDDIFMT_A8:
                if (staging)
                    break;
                return STATUS_NOT_SUPPORTED;
            default:
                return STATUS_NOT_SUPPORTED;
        }
    }

    if (!pStandardAllocation->pResourcePrivateDriverData || !pStandardAllocation->pAllocationPrivateDriverData)
    {
        pStandardAllocation->ResourcePrivateDriverDataSize = sizeof(VIOGPU_CREATE_RESOURCE_EXCHANGE);
        // EX carries the trailing lookup cookie written below.  The size is
        // UMD-facing ABI and must match the paired user-mode driver.
        pStandardAllocation->AllocationPrivateDriverDataSize = sizeof(VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX);
        return STATUS_SUCCESS;
    }

    VIOGPU_CREATE_ALLOCATION_EXCHANGE *allocationExchange =
        (VIOGPU_CREATE_ALLOCATION_EXCHANGE *)pStandardAllocation->pAllocationPrivateDriverData;
    {
        // Standard allocations are created in one process/session context and
        // opened from others, where GetHandleData, the create->open pairing,
        // and the KMT map all miss.  dxgkrnl replays these bytes at every
        // open, so a unique cookie recorded here resolves those opens.  Bit 63
        // namespaces KMD-minted cookies.
        static volatile LONG64 s_StdAllocCookieCounter = 0;
        ((VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX *)allocationExchange)->LookupCookie =
            (1ULL << 63) | ((ULONGLONG)pStandardAllocation->StandardAllocationType << 56) |
            ((ULONGLONG)(gdi ? gdiSurface->Type : 0) << 52) |
            ((ULONGLONG)InterlockedIncrement64(&s_StdAllocCookieCounter) & ((1ULL << 52) - 1));
    }

    // TODO: make this work with blob
    allocationExchange->Type = VIOGPU_RESOURCE_TYPE_3D;

    allocationExchange->Options3D.target = 2;
    allocationExchange->Options3D.format = VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM;
    allocationExchange->Options3D.bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW |
                                         VIRGL_BIND_DISPLAY_TARGET | VIRGL_BIND_SCANOUT;

    allocationExchange->Options3D.width = 1024;
    allocationExchange->Options3D.height = 768;
    allocationExchange->Options3D.depth = 1;

    allocationExchange->Options3D.array_size = 1;
    allocationExchange->Options3D.last_level = 0;
    allocationExchange->Options3D.nr_samples = 0;
    allocationExchange->Options3D.flags = 0;

    switch (pStandardAllocation->StandardAllocationType)
    {
        case D3DKMDT_STANDARDALLOCATION_GDISURFACE:
            {
                auto *surface = pStandardAllocation->pCreateGdiSurfaceData;
                const bool alpha = surface->Format == D3DDDIFMT_A8;
                surface->Pitch = alpha ? ((surface->Width + 3) & ~3u) : surface->Width * 4;
                auto &options = allocationExchange->Options3D;
                options.width = surface->Width;
                options.height = surface->Height;
                options.format = alpha ? VIRTIO_GPU_FORMAT_A8_UNORM : ColorFormat(surface->Format);
                options.bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW;
                options.flags = surface->Type == D3DKMDT_GDISURFACE_STAGING_CPUVISIBLE
                    ? VIRGL_RESOURCE_FLAG_MAP_COHERENT : 0;
                allocationExchange->Size = (ULONGLONG)surface->Pitch * surface->Height;
                return STATUS_SUCCESS;
            }

        case D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE:
            {
                D3DKMDT_SHAREDPRIMARYSURFACEDATA *surfaceData = pStandardAllocation->pCreateSharedPrimarySurfaceData;
                //[in] UINT                           Width;
                //[in] UINT                           Height;
                //[in] D3DDDIFORMAT                   Format;

                allocationExchange->Options3D.width = surfaceData->Width;
                allocationExchange->Options3D.height = surfaceData->Height;
                allocationExchange->Options3D.format = ColorFormat(surfaceData->Format);
                allocationExchange->Size = (ULONGLONG)surfaceData->Width * (ULONGLONG)surfaceData->Height * 4;

                DbgPrint(TRACE_LEVEL_ERROR,
                         ("<--- %s shared primary surface: width=%d, height=%d, format=%d\n",
                          __FUNCTION__,
                          surfaceData->Width,
                          surfaceData->Height,
                          surfaceData->Format));
                return STATUS_SUCCESS;
            }

        case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE:
            {
                D3DKMDT_SHADOWSURFACEDATA *surfaceData = pStandardAllocation->pCreateShadowSurfaceData;
                //[in] UINT                           Width;
                //[in] UINT                           Height;
                //[in] D3DDDIFORMAT                   Format;

                allocationExchange->Options3D.width = surfaceData->Width;
                allocationExchange->Options3D.height = surfaceData->Height;
                allocationExchange->Options3D.format = ColorFormat(surfaceData->Format);
                allocationExchange->Size = (ULONGLONG)surfaceData->Width * (ULONGLONG)surfaceData->Height * 4;

                allocationExchange->Options3D.flags |= VIRGL_RESOURCE_FLAG_MAP_COHERENT;

                surfaceData->Pitch = surfaceData->Width * 4;
                DbgPrint(TRACE_LEVEL_ERROR,
                         ("<--- %s shadow surface: width=%d, height=%d, format=%d\n",
                          __FUNCTION__,
                          surfaceData->Width,
                          surfaceData->Height,
                          surfaceData->Format));
                return STATUS_SUCCESS;
            }

        case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE:
            {
                D3DKMDT_STAGINGSURFACEDATA *surfaceData = pStandardAllocation->pCreateStagingSurfaceData;
                //[in] UINT                           Width;
                //[in] UINT                           Height;
                //[in] D3DDDIFORMAT                   Format;

                allocationExchange->Options3D.width = surfaceData->Width;
                allocationExchange->Options3D.height = surfaceData->Height;
                allocationExchange->Options3D.format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
                allocationExchange->Size = (ULONGLONG)surfaceData->Width * (ULONGLONG)surfaceData->Height * 4;

                allocationExchange->Options3D.flags |= VIRGL_RESOURCE_FLAG_MAP_COHERENT;

                surfaceData->Pitch = surfaceData->Width * 4;
                DbgPrint(TRACE_LEVEL_ERROR, ("<--- %s staging surface\n", __FUNCTION__));
                return STATUS_SUCCESS;
            }

        default:
            {
                DbgPrint(TRACE_LEVEL_FATAL, ("<--- Unknown standard allocation type \n"));
                return STATUS_NOT_SUPPORTED;
            }
    }
}

NTSTATUS VioGpuAllocation::DxgkCreateAllocation(VioGpuAdapter *adapter, DXGKARG_CREATEALLOCATION *pCreateAllocation)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s\n", __FUNCTION__));

    // Only element [0] is ever filled in below, so a multi-allocation create
    // would hand dxgkrnl uninitialised hAllocation values to destroy later.
    // The paired UMD always asks for exactly one.
    if (pCreateAllocation->NumAllocations != 1)
    {
        DbgPrint(TRACE_LEVEL_ERROR,
                 ("<--- %s unsupported NumAllocations %d\n", __FUNCTION__, pCreateAllocation->NumAllocations));
        return STATUS_INVALID_PARAMETER;
    }

    DXGK_ALLOCATIONINFO *allocationInfo = pCreateAllocation->pAllocationInfo;


    if (max(allocationInfo->PrivateDriverDataSize, pCreateAllocation->PrivateDriverDataSize) <
        sizeof(VIOGPU_CREATE_ALLOCATION_EXCHANGE))
    {
        DbgPrint(TRACE_LEVEL_ERROR, ("<--- %s private driver data is too small (%d and %d < %zu)\n",
                                     __FUNCTION__,
                                     allocationInfo->PrivateDriverDataSize,
                                     pCreateAllocation->PrivateDriverDataSize,
                                     sizeof(VIOGPU_CREATE_ALLOCATION_EXCHANGE)));
        return STATUS_INVALID_PARAMETER;
    }

    VIOGPU_CREATE_ALLOCATION_EXCHANGE *resourceExchange = (VIOGPU_CREATE_ALLOCATION_EXCHANGE *)allocationInfo->pPrivateDriverData;
    UINT privateDataSize = allocationInfo->PrivateDriverDataSize;

    if (pCreateAllocation->PrivateDriverDataSize > privateDataSize)
    {
        resourceExchange = (VIOGPU_CREATE_ALLOCATION_EXCHANGE *)pCreateAllocation->pPrivateDriverData;
        privateDataSize = pCreateAllocation->PrivateDriverDataSize;
    }

    VioGpuAllocation *allocation = NULL;
    VioGpuAllocation *aliasSource = NULL;
    const bool hasAliasData = privateDataSize == sizeof(VIOGPU_CREATE_ALLOCATION_ALIAS);
    const bool adoptedShare = resourceExchange->Type == VIOGPU_RESOURCE_TYPE_SHARED &&
        resourceExchange->OptionsShared.create_ctx_id == VIOGPU_SHARED_IMPORT_CTX;
    const bool importAlias = resourceExchange->Type == VIOGPU_RESOURCE_TYPE_IMPORT;
    if (hasAliasData && (adoptedShare || importAlias))
    {
        const auto *alias = reinterpret_cast<const VIOGPU_CREATE_ALLOCATION_ALIAS *>(resourceExchange);
        aliasSource = alias->SourceCookie ? adapter->EscapeAllocationRef(alias->SourceCookie, 0) : NULL;
        const ULONGLONG resId = adoptedShare ? resourceExchange->OptionsShared.blob_id
                                            : resourceExchange->OptionsImport.res_id;
        if (aliasSource == NULL || !aliasSource->IsHost3dBlob() || !aliasSource->IsCreated() ||
            !resId || aliasSource->GetId() != resId ||
            (importAlias && resourceExchange->Size != aliasSource->GetSize()) ||
            (adoptedShare ? aliasSource->m_IsImport :
                !aliasSource->m_IsShared || aliasSource->m_AliasSource == NULL) ||
            !aliasSource->IsOpenInProcess(PsGetCurrentProcess()))
        {
            if (aliasSource != NULL)
                aliasSource->Release();
            return STATUS_ACCESS_DENIED;
        }
    }

    if (aliasSource && ReadAcquire(&aliasSource->m_BarBltWidth))
    {
        const auto &shared = resourceExchange->OptionsShared;
        if (!adoptedShare || shared.primary || shared.format != 87 ||
            !shared.width || !shared.height || shared.width > (ULONG)aliasSource->m_BarBltWidth ||
            shared.height > aliasSource->m_BarBltHeight ||
            resourceExchange->Size != aliasSource->GetSize())
        {
            aliasSource->Release();
            return STATUS_INVALID_PARAMETER;
        }
    }

    switch (resourceExchange->Type) {
        case VIOGPU_RESOURCE_TYPE_3D:
            allocation = new (NonPagedPoolNx) VioGpuAllocation(adapter, &resourceExchange->Options3D, resourceExchange->Size);
            break;
        case VIOGPU_RESOURCE_TYPE_BLOB:
            // Actual resource creation is deferred to a later time (render)
            allocation = new (NonPagedPoolNx) VioGpuAllocation(adapter, &resourceExchange->OptionsBlob, resourceExchange->Size);
            break;
        case VIOGPU_RESOURCE_TYPE_IMPORT:
            // Adopts an existing host res_id; no mint, no RESOURCE_CREATE_BLOB.
            allocation = new (NonPagedPoolNx) VioGpuAllocation(adapter, &resourceExchange->OptionsImport, resourceExchange->Size);
            break;
        case VIOGPU_RESOURCE_TYPE_SHARED:
            // Blob-backed shared/presentable texture (dmabuf export staged by
            // the UMD; res_id minted here, bound at first open).
            allocation = new (NonPagedPoolNx) VioGpuAllocation(adapter, &resourceExchange->OptionsShared, resourceExchange->Size);
            break;
        default:
            DbgPrint(TRACE_LEVEL_ERROR, ("<--- %s invalid resource type %d\n", __FUNCTION__, resourceExchange->Type));
            return STATUS_INVALID_PARAMETER;
    }

    if (allocation == NULL)
    {
        if (aliasSource != NULL)
            aliasSource->Release();
        DbgPrint(TRACE_LEVEL_ERROR, ("<--- %s failed to allocate VioGpuAllocation\n", __FUNCTION__));
        return STATUS_NO_MEMORY;
    }

    allocation->m_AliasSource = aliasSource;
    if (g_VioGpuSyncTiming && allocation->m_Id)
    {
        static volatile LONG s_ProvenanceId = 0;
        auto &trace = allocation->m_BltProvenance;
        trace.AllocationId = (ULONG)InterlockedIncrement(&s_ProvenanceId);
        trace.ResourceId = allocation->m_Id;
        trace.ResourceType = resourceExchange->Type;
        trace.CreatePid = HandleToULong(PsGetCurrentProcessId());
        trace.CreateQpc = KeQueryPerformanceCounter(NULL).QuadPart;
        if (resourceExchange->Type == VIOGPU_RESOURCE_TYPE_3D)
        {
            trace.Width = resourceExchange->Options3D.width;
            trace.Height = resourceExchange->Options3D.height;
        }
        else if (resourceExchange->Type == VIOGPU_RESOURCE_TYPE_SHARED)
        {
            trace.Width = resourceExchange->OptionsShared.width;
            trace.Height = resourceExchange->OptionsShared.height;
        }
    }
    allocationInfo->hAllocation = allocation->ToHandle();
    // The lookup cookie rides after the exchange when the authoring side wrote
    // one; its presence is signalled by the private-data size.  Recording it
    // here is what lets cross-process opens resolve when every handle path
    // misses.
    {
        ULONGLONG cookie = 0;
        if (privateDataSize >= sizeof(VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX))
        {
            cookie = ((VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX *)resourceExchange)->LookupCookie;
            if (resourceExchange->Type == VIOGPU_RESOURCE_TYPE_3D && (cookie >> 63))
            {
                allocation->m_StandardAllocationType = (ULONG)((cookie >> 56) & 0x7f);
                if (allocation->m_StandardAllocationType == D3DKMDT_STANDARDALLOCATION_GDISURFACE)
                    allocation->m_GdiSurfaceType = (ULONG)((cookie >> 52) & 0xf);
                allocation->m_BltProvenance.StandardType = allocation->m_StandardAllocationType;
            }
        }
        // Shared/presentable textures are UMD-authored and carry no trailing
        // cookie, but (create_ctx_id, blob_id) is already unique among live
        // shared textures, since the pending blob is staged per transport
        // context with a per-context-monotonic blob_id.  DWM opens these
        // cross-process; with no resolution path the open fails and dwmcore
        // fail-fasts, blacking the desktop and taking every D3D app with it.
        if (cookie == 0 && resourceExchange->Type == VIOGPU_RESOURCE_TYPE_SHARED)
        {
            cookie = VioGpuSharedTexCookie(resourceExchange->OptionsShared.create_ctx_id,
                                           resourceExchange->OptionsShared.blob_id);
        }
        if (cookie != 0)
        {
            adapter->CookieMapInsert(cookie, allocation);
            DbgPrint(TRACE_LEVEL_VERBOSE,
                     ("%s cookie=%llx -> alloc=%p\n", __FUNCTION__, cookie, allocation));
        }
    }
    // Queue for the paired in-create DxgkDdiOpenAllocation, which is the only
    // way to reach allocations that carry no lookup cookie.
    adapter->PendingCreatePush(allocation);

    // Only mint a resource for the first allocation of one: when dxgkrnl adds
    // an allocation to an existing resource it passes that resource's handle
    // back in, and overwriting it stranded the previous VioGpuResource (only
    // the final handle is ever destroyed).
    if (pCreateAllocation->Flags.Resource && pCreateAllocation->hResource == NULL)
    {
        VioGpuResource *resource = new (NonPagedPoolNx) VioGpuResource();
        if (resource == NULL)
        {
            DbgPrint(TRACE_LEVEL_ERROR, ("<--- %s failed to allocate VioGpuResource\n", __FUNCTION__));
            // Release() unwinds the cookie/pending-create registrations above
            // via ~VioGpuAllocation.
            allocationInfo->hAllocation = NULL;
            allocation->Release();
            return STATUS_NO_MEMORY;
        }
        pCreateAllocation->hResource = resource->ToHandle();
    }

    allocationInfo->Alignment = 0;
    allocationInfo->Size = (SIZE_T)resourceExchange->Size;
    allocationInfo->PitchAlignedSize = 0;
    allocationInfo->HintedBank.Value = 0;
    allocationInfo->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_NORMAL;
    allocationInfo->Flags.Value = 0;
    allocationInfo->MaximumRenamingListLength = 0;
    allocationInfo->pAllocationUsageHint = NULL;
    allocationInfo->PhysicalAdapterIndex = 0;

    allocationInfo->PreferredSegment.Value = 0;
    // Every [out] field must be written: the type-specific blocks below only
    // set EvictionSegmentSet for 3D and SHARED, leaving BLOB/IMPORT to inherit
    // whatever was in the caller's array.
    allocationInfo->EvictionSegmentSet = 0;

    switch (resourceExchange->Type) {
        case VIOGPU_RESOURCE_TYPE_3D:
            DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s 3d res_id=%d size=%d %dx%d\n",
                                           __FUNCTION__,
                                           allocation->GetId(),
                                           allocationInfo->Size,
                                           resourceExchange->Options3D.width,
                                           resourceExchange->Options3D.height));
            allocationInfo->EvictionSegmentSet = 1; // don't use apperture for eviction
            allocationInfo->PreferredSegment.SegmentId0 = 1;
            allocationInfo->PreferredSegment.Direction0 = 0;
            allocationInfo->Flags.CpuVisible = TRUE;
            if (allocation->m_StandardAllocationType == D3DKMDT_STANDARDALLOCATION_GDISURFACE)
                allocationInfo->Flags.CpuVisible = allocation->m_GdiSurfaceType == D3DKMDT_GDISURFACE_STAGING_CPUVISIBLE;
            // Coherent 3D resources (the win32k staging and shadow surfaces
            // behind redirected blt-model presents, see
            // GetStandardAllocationDriverData) are read and written by the
            // CPU: dxgkrnl copies the staging surface into the window's
            // redirection bitmap with GDI on the presenting thread after
            // TRANSFER_FROM_HOST fills it, and GDI renders into the shadow
            // surface.  VidMm backs a CpuVisible allocation with
            // write-combined system memory unless Cached is set, and
            // write-combined reads are uncached bus transactions that
            // dominate that copy.  Write-back backing is what an allocation
            // the CPU reads calls for, it matches the host's write-back
            // mapping of the same pages, and segment 1 is a cache-coherent
            // aperture, so VidMm adds no flushes.  Primaries are never
            // MAP_COHERENT, so this cannot set Cached on one.
            if (resourceExchange->Options3D.flags & VIRGL_RESOURCE_FLAG_MAP_COHERENT)
            {
                allocationInfo->Flags.Cached = TRUE;
            }
            allocationInfo->SupportedReadSegmentSet = 0b1;
            allocationInfo->SupportedWriteSegmentSet = 0b1;
            break;
        case VIOGPU_RESOURCE_TYPE_BLOB:
            DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s blob res_id=%d size=%d\n",
                                           __FUNCTION__,
                                           allocation->GetId(),
                                           allocationInfo->Size));
            if (allocation->IsGuestBlob())
            {
                //allocationInfo->EvictionSegmentSet = 0b01; // don't use apperture for eviction
                allocationInfo->PreferredSegment.SegmentId0 = 1;
                allocationInfo->PreferredSegment.Direction0 = 0;
                allocationInfo->Flags.CpuVisible = TRUE;
                allocationInfo->SupportedReadSegmentSet = 0b1;
                allocationInfo->SupportedWriteSegmentSet = 0b1;
            }
            else
            {
                // EvictionSegmentSet lists the segments an allocation may be
                // evicted TO, which must be aperture/system memory. Segment 2
                // is the non-aperture host shmem BAR (the residence, not an
                // eviction target); naming it here is invalid and the video
                // memory manager rejects the allocation (STATUS_INVALID_-
                // PARAMETER). Leave it 0, matching the guest-blob branch:
                // these host-backed BAR blobs are effectively pinned.
                allocationInfo->PreferredSegment.SegmentId0 = 2;
                allocationInfo->PreferredSegment.Direction0 = 0;
                // The KMD maps these BAR blobs directly. VidMm rejects
                // CPU-visible shared allocations backed by this non-aperture BAR.
                const auto &blob = resourceExchange->OptionsBlob;
                const bool kmdCpuMap = privateDataSize >= sizeof(VIOGPU_CREATE_ALLOCATION_EXCHANGE_FLAGS) &&
                    blob.blob_mem == VIOGPU_BLOB_MEM_HOST3D && blob.blob_id != 0 &&
                    (blob.blob_flags == VIOGPU_BLOB_FLAG_USE_MAPPABLE ||
                     blob.blob_flags == (VIOGPU_BLOB_FLAG_USE_MAPPABLE | VIOGPU_BLOB_FLAG_USE_SHAREABLE)) &&
                    (reinterpret_cast<const VIOGPU_CREATE_ALLOCATION_EXCHANGE_FLAGS *>(resourceExchange)->Flags &
                     VIOGPU_ALLOCATION_FLAG_KMD_CPU_MAP) != 0;
                allocationInfo->Flags.CpuVisible = !kmdCpuMap && (blob.blob_flags & VIOGPU_BLOB_FLAG_USE_MAPPABLE);
                // AccessedPhysically + ExplicitResidencyNotification were both
                // rejected by the video memory manager here (STATUS_INVALID_-
                // PARAMETER on D3DKMTCreateAllocation, observed on the Neptune
                // ring). The working 3D/guest-blob branches set neither, so
                // mirror them: a CpuVisible allocation in the CpuVisible shmem
                // segment is addressed through its CpuTranslatedAddress.
                // allocationInfo->Flags.Swizzled = TRUE;
                allocationInfo->SupportedReadSegmentSet = 0b10;
                allocationInfo->SupportedWriteSegmentSet = 0b10;
            }
            break;
        case VIOGPU_RESOURCE_TYPE_IMPORT:
            DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s import res_id=%d size=%lld\n",
                                           __FUNCTION__,
                                           allocation->GetId(),
                                           allocationInfo->Size));
            // Host-backed alias of an existing dmabuf res_id: residency matches
            // a non-mappable HOST3D blob (host shmem BAR segment, pinned; not
            // CpuVisible -- the guest never maps the host dmabuf).
            allocationInfo->PreferredSegment.SegmentId0 = 2;
            allocationInfo->PreferredSegment.Direction0 = 0;
            allocationInfo->Flags.CpuVisible = FALSE;
            allocationInfo->SupportedReadSegmentSet = 0b10;
            allocationInfo->SupportedWriteSegmentSet = 0b10;
            break;
        case VIOGPU_RESOURCE_TYPE_SHARED:
            // Reside in the CPU-visible aperture (segment 1) with DXGK-supplied
            // backing pages, like a 3D allocation. The pages are never read --
            // the content is the host texture's dmabuf -- but segment 1 both
            // satisfies the video memory manager for a shareable allocation and
            // lets dxgkrnl accept a primary as a VidPnSource scanout target.
            DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s shared res_id=%d blob_id=0x%llx size=%d %dx%d primary=%d\n",
                                           __FUNCTION__,
                                           allocation->GetId(),
                                           resourceExchange->OptionsShared.blob_id,
                                           allocationInfo->Size,
                                           resourceExchange->OptionsShared.width,
                                           resourceExchange->OptionsShared.height,
                                           resourceExchange->OptionsShared.primary));
            allocationInfo->EvictionSegmentSet = 1;
            allocationInfo->PreferredSegment.SegmentId0 = 1;
            allocationInfo->PreferredSegment.Direction0 = 0;
            allocationInfo->Flags.CpuVisible = TRUE;
            // Non-primary shared surfaces are the composited window surfaces
            // that dxgkrnl's GDI present copy writes into, so they take
            // write-back backing for the same reason as the coherent 3D case
            // above.  Cached is not permitted on a primary surface, so
            // scanout primaries keep the write-combined default.
            if (!resourceExchange->OptionsShared.primary)
            {
                allocationInfo->Flags.Cached = TRUE;
            }
            allocationInfo->SupportedReadSegmentSet = 0b1;
            allocationInfo->SupportedWriteSegmentSet = 0b1;
            if (resourceExchange->OptionsShared.primary)
            {
                // Promote to the active scanout source as soon as the runtime
                // mints it: the runtime owns rotation between back buffers,
                // and the most recently created primary is what the runtime
                // is presenting from until the first flip latches a source.
                adapter->vidpn.SetScanoutSource(allocation);
            }
            break;
    }

    return STATUS_SUCCESS;
}

// Minimal DXGI_FORMAT -> D3DDDIFORMAT mapping for the shared-allocation
// describe path. Numeric DXGI values avoid an interface-only dxgiformat.h
// dependency in the miniport. Unknown formats fall back to A8R8G8B8, the
// layout DWM's shared surfaces use.
static D3DDDIFORMAT VioGpuDxgiFormatToD3DDDI(UINT dxgiFormat)
{
    switch (dxgiFormat) {
    case 87: /* DXGI_FORMAT_B8G8R8A8_UNORM */ return D3DDDIFMT_A8R8G8B8;
    case 88: /* DXGI_FORMAT_B8G8R8X8_UNORM */ return D3DDDIFMT_X8R8G8B8;
    case 28: /* DXGI_FORMAT_R8G8B8A8_UNORM */ return D3DDDIFMT_A8B8G8R8;
    default:                                  return D3DDDIFMT_A8R8G8B8;
    }
}

NTSTATUS VioGpuAllocation::DescribeAllocation(DXGKARG_DESCRIBEALLOCATION *pDescribeAllocation)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s res_id=%d\n", __FUNCTION__, m_Id));

    auto lock_guard = LockGuard();

    if (m_IsShared) {
        // Host-COM-backed share: dimensions/format come from the producer's
        // descriptor; there is no virtio resource to query.
        pDescribeAllocation->Width = m_SharedWidth;
        pDescribeAllocation->Height = m_SharedHeight;
        pDescribeAllocation->PrivateDriverFormatAttribute = 0;
        pDescribeAllocation->Format = VioGpuDxgiFormatToD3DDDI(m_SharedFormat);
        pDescribeAllocation->MultisampleMethod.NumQualityLevels = 0;
        pDescribeAllocation->MultisampleMethod.NumSamples = 1;
        // Same rate as every other allocation: a primary described at a
        // different rate than the committed mode makes the compositor
        // treat the device as stale.
        pDescribeAllocation->RefreshRate = m_adapter->vidpn.GetActiveRefreshRate();
        return STATUS_SUCCESS;
    }

    if (m_BarBltWidth) {
        pDescribeAllocation->Width = m_BarBltWidth;
        pDescribeAllocation->Height = m_BarBltHeight;
        pDescribeAllocation->Format = D3DDDIFMT_A8R8G8B8;
        pDescribeAllocation->PrivateDriverFormatAttribute = 0;
        pDescribeAllocation->MultisampleMethod.NumQualityLevels = 0;
        pDescribeAllocation->MultisampleMethod.NumSamples = 1;
        pDescribeAllocation->RefreshRate = m_adapter->vidpn.GetActiveRefreshRate();
        return STATUS_SUCCESS;
    }

    if (m_IsBlob) {
        if (!m_Blob.InfoValid) {
            DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s res_id=%d does not have valid info\n", __FUNCTION__, m_Id));
            return STATUS_INVALID_PARAMETER;
        }

        pDescribeAllocation->Width = m_Blob.Info.width;
        pDescribeAllocation->Height = m_Blob.Info.height;
        pDescribeAllocation->PrivateDriverFormatAttribute = 0;

        pDescribeAllocation->Format = VioGpuToD3DDDIColorFormat((virtio_gpu_formats)m_Blob.Info.format);
    } else {
        pDescribeAllocation->Width = m_3dOptions.width;
        pDescribeAllocation->Height = m_3dOptions.height;
        pDescribeAllocation->PrivateDriverFormatAttribute = 0;

        pDescribeAllocation->Format = VioGpuToD3DDDIColorFormat((virtio_gpu_formats)m_3dOptions.format);
    }

    // Multisample mirrors the resource's nr_samples: 0 or 1 means
    // non-MSAA, anything else is MSAA with a single quality level
    // (vendor-specific quality variants are not surfaced). Blob
    // resources don't expose nr_samples, so treat them as non-MSAA.
    UINT nr_samples = m_IsBlob ? 0 : m_3dOptions.nr_samples;
    if (nr_samples > 1)
    {
        pDescribeAllocation->MultisampleMethod.NumQualityLevels = 1;
        pDescribeAllocation->MultisampleMethod.NumSamples = (UCHAR)nr_samples;
    }
    else
    {
        pDescribeAllocation->MultisampleMethod.NumQualityLevels = 0;
        pDescribeAllocation->MultisampleMethod.NumSamples = 1;
    }

    pDescribeAllocation->RefreshRate = m_adapter->vidpn.GetActiveRefreshRate();

    return STATUS_SUCCESS;
};

void VioGpuAllocation::SetSegmentPlacement(UINT segmentId, ULONGLONG addr, const char *source)
{
    // Paging ops deliver segment-RELATIVE offsets while allocation lists
    // deliver segment-GLOBAL addresses.  Both segment sizes (1 GB aperture,
    // 8 GB shmem) are smaller than their base addresses, so comparing against
    // the base disambiguates the two.
    ULONGLONG base = (segmentId == 2)   ? VioGpuAdapter::SHMEM_GPU_BASE_VA
                     : (segmentId == 1) ? 0xC0000000ull
                                        : 0;
    ULONGLONG global = (addr >= base) ? addr : base + addr;
    m_SegmentAddress.QuadPart = (LONGLONG)global;
    if (IsBlob() && segmentId == 2)
    {
        // Single placement authority: once the KMD-owned window placed
        // this blob, no other caller may move its map offset (guest
        // window and host MAP_BLOB both hang off it -- see the Patch
        // path comment in viogpu_command.cpp).
        ULONGLONG off = global - VioGpuAdapter::SHMEM_GPU_BASE_VA;
        if (m_KmdShmem.Placed && off != m_Blob.MapOffset)
        {
            DbgPrint(TRACE_LEVEL_WARNING,
                     ("%s res_id=%d KEEPING kmd-owned mapoff=0x%llx (caller %s wanted 0x%llx)\n",
                      __FUNCTION__, m_Id, m_Blob.MapOffset, source, off));
        }
        else
        {
            m_Blob.MapOffset = off;
        }
    }
    DbgPrint(TRACE_LEVEL_VERBOSE,
             ("%s res_id=%d seg=%u addr=0x%llx via %s -> segaddr=0x%llx mapoff=0x%llx\n",
              __FUNCTION__, m_Id, segmentId, addr, source, global,
              (IsBlob() && segmentId == 2) ? m_Blob.MapOffset : 0ull));
}

NTSTATUS VioGpuAllocation::MapApertureSegment(DXGKARG_BUILDPAGINGBUFFER *pBuildPagingBuffer)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s res_id=%d\n", __FUNCTION__, m_Id));

    size_t pageCount = pBuildPagingBuffer->MapApertureSegment.NumberOfPages;
    size_t mdlPageOffset = pBuildPagingBuffer->MapApertureSegment.MdlOffset;

    MDL *pMdl = pBuildPagingBuffer->MapApertureSegment.pMdl;

    if (!IsBlob() || IsGuestBlob()) {
        if (!AttachBacking(pMdl, pageCount, mdlPageOffset))
        {
            // Every transfer against this res_id now moves nothing, so say
            // so loudly.  The status cannot carry it: dxgkrnl treats any
            // failure other than ALLOCATION_BUSY / INSUFFICIENT_DMA_BUFFER
            // as fatal, and retrying through INSUFFICIENT_DMA_BUFFER spins
            // -- VidMm hands back a fresh paging buffer, which is not what
            // ran out.  DetachBacking is gated on the attach having landed
            // so the host is not asked to detach backing it never received.
            DbgPrint(TRACE_LEVEL_ERROR,
                     ("<--- %s res_id=%d aperture mapped with NO host backing\n", __FUNCTION__, m_Id));
        }
        SetDxPhysicalAddress(pBuildPagingBuffer->MapApertureSegment.OffsetInPages * PAGE_SIZE);
        return STATUS_SUCCESS;
    }

    // Host-only blob (e.g. an IMPORT primary aliasing a host dmabuf): the
    // content lives host-side and nothing reads it through the aperture,
    // but VidMm still pages the allocation in when a DMA submission
    // references it (the flip present's fenced EXECBUF does).  Accept the
    // map as bookkeeping; failing it fails the paging operation, which
    // dxgkrnl escalates to a bugcheck.
    SetDxPhysicalAddress(pBuildPagingBuffer->MapApertureSegment.OffsetInPages * PAGE_SIZE);
    return STATUS_SUCCESS;
}

NTSTATUS VioGpuAllocation::UnmapApertureSegment(DXGKARG_BUILDPAGINGBUFFER *pBuildPagingBuffer)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s res_id=%d\n", __FUNCTION__, m_Id));

    UNREFERENCED_PARAMETER(pBuildPagingBuffer);
    DetachBacking();
    return STATUS_SUCCESS;
}

NTSTATUS VioGpuAllocation::EscapeResourceInfo(VIOGPU_RES_INFO_REQ *resInfo,
                                               VioGpuDevice *pMapDevice, BarViewMode mode)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s res_id=%d isBlob=%d\n", __FUNCTION__, m_Id, m_IsBlob));

    auto lock_guard = LockGuard();

    // VidMm never commits our host-backed blobs into the shmem
    // segment under GpuMmu (locks hand out system staging pages), so the
    // KMD owns placement: suballocate a shmem offset, map BAR+offset into
    // the calling process, and return the VA -- the UMD uses it instead
    // of D3DKMTLock.  The escape runs in-process, so the user mapping
    // lands in the right address space.
    const bool acquire = mode == BarViewMode::Acquire;
    const bool mappable = IsMappable();
    if (acquire && (!mappable || !pMapDevice))
        return STATUS_INVALID_PARAMETER;

    if (mode != BarViewMode::Query && mappable)
    {
        const LONG epoch = m_adapter->BarViewEpoch();
        if (m_adapter->BarViewsBlocked())
            return STATUS_DEVICE_NOT_READY;
        if (!m_KmdShmem.Placed)
        {
            ULONGLONG off = m_adapter->ShmemAlloc((SIZE_T)m_Size);
            if (off != (ULONGLONG)-1)
            {
                // Place before setting the latch: SetSegmentPlacement refuses
                // to move a KMD-owned offset once Placed is set.
                SetSegmentPlacement(2, off, "kmd-owned");
                m_KmdShmem.Placed = TRUE;
                m_KmdShmem.MapSize = (SIZE_T)m_Size;
            }
        }
        // One mapping per calling process: a shared blob is RES_INFO'd both by
        // its creator and by cross-process openers, and each needs the window
        // in its own address space.  A single-owner slot would starve whichever
        // process came second into the D3DKMTLock fallback, which under GpuMmu
        // hands out staging pages and corrupts data silently.
        PVOID userVa = NULL;
        KmdShmemMapping *view = NULL;
        if (m_KmdShmem.Placed)
        {
            PEPROCESS self = PsGetCurrentProcess();
            for (KmdShmemMapping *m = m_KmdShmem.Maps; m != NULL; m = m->Next)
            {
                if (m->Process == self)
                {
                    // Keep the old pointer tied to its existing lease until release.
                    if (m->Epoch != epoch)
                        return STATUS_DEVICE_REMOVED;
                    view = m;
                    userVa = m->UserVa;
                    break;
                }
            }
            if (acquire && !m_Blob.Mapped && !MapBlobSyncLocked(pMapDevice))
            {
                return STATUS_DEVICE_NOT_READY;
            }
            if (userVa == NULL)
            {
                // Build the MDL over the physical BAR range directly:
                // MmBuildMdlForNonPagedPool is only reliable for real nonpaged
                // pool and yields wrong PFNs past the first few pages of an
                // MmMapIoSpaceEx range.
                ULONGLONG pa = m_adapter->GetShmemPA() + m_Blob.MapOffset;
                PMDL mdl = IoAllocateMdl((PVOID)(ULONG_PTR)pa, (ULONG)m_KmdShmem.MapSize, FALSE, FALSE, NULL);
                if (mdl != NULL)
                {
                    PPFN_NUMBER pfns = MmGetMdlPfnArray(mdl);
                    ULONG pages = (ULONG)ADDRESS_AND_SIZE_TO_SPAN_PAGES(pa, m_KmdShmem.MapSize);
                    for (ULONG i = 0; i < pages; i++)
                    {
                        pfns[i] = (PFN_NUMBER)((pa >> PAGE_SHIFT) + i);
                    }
                    mdl->MdlFlags |= MDL_PAGES_LOCKED;
                    __try
                    {
                        // CACHED (WB), matching the host: the render server
                        // maps these memfd pages write-back and virglrenderer
                        // reports MAP_CACHE_CACHED for them.  Under
                        // honor-guest-pat=on a WC guest mapping of host-WB
                        // pages is the SDM-undefined WB/WC alias and produces
                        // stale reads; the Linux guest maps these blobs WB
                        // for the same reason.
                        userVa = MmMapLockedPagesSpecifyCache(mdl, UserMode, MmCached, NULL, FALSE,
                                                              NormalPagePriority);
                    }
                    __except (EXCEPTION_EXECUTE_HANDLER)
                    {
                        DbgPrint(TRACE_LEVEL_ERROR,
                                 ("%s res_id=%d user map raised 0x%x\n", __FUNCTION__, m_Id, GetExceptionCode()));
                    }
                    KmdShmemMapping *node = NULL;
                    if (userVa != NULL)
                    {
                        node = (KmdShmemMapping *)ExAllocatePoolZero(NonPagedPoolNx, sizeof(KmdShmemMapping),
                                                                     VIOGPUTAG);
                    }
                    if (node != NULL)
                    {
                        // Reference the process: entries are pointer-
                        // compared, and an unreferenced EPROCESS could be
                        // reused by a new process after the owner dies.
                        ObReferenceObject(self);
                        node->Process = self;
                        node->Mdl = mdl;
                        node->UserVa = userVa;
                        node->Epoch = epoch;
                        view = node;
                        node->Next = m_KmdShmem.Maps;
                        m_KmdShmem.Maps = node;
                    }
                    else
                    {
                        if (userVa != NULL)
                        {
                            MmUnmapLockedPages(userVa, mdl);
                            userVa = NULL;
                        }
                        IoFreeMdl(mdl);
                    }
                }
                DbgPrint(TRACE_LEVEL_VERBOSE,
                         ("%s res_id=%d kmd-owned shmem off=0x%llx size=%zu pa=0x%llx uva=%p proc=%p\n",
                          __FUNCTION__, m_Id, m_Blob.MapOffset, m_KmdShmem.MapSize, pa, userVa, self));
            }
        }
        if (userVa == NULL)
        {
            // Without a mapping the UMD would fall back to D3DKMTLock,
            // which under GpuMmu hands out staging pages -- reads and
            // writes silently land in the wrong memory.  Fail loudly.
            DbgPrint(TRACE_LEVEL_ERROR,
                     ("%s res_id=%d no shmem mapping (placed=%d) -- failing RES_INFO\n",
                      __FUNCTION__, m_Id, m_KmdShmem.Placed));
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        resInfo->UserVa = (ULONGLONG)(ULONG_PTR)userVa;
        if (acquire)
        {
            if (view->References == MAXULONG)
                return STATUS_INSUFFICIENT_RESOURCES;
            ++view->References;
        }
        else
        {
            view->Legacy = TRUE;
        }

        // The window is placed and mapped into this process, but it is only
        // backed once the host has mapped the blob's memory behind it.  Do
        // that here, synchronously, so RES_INFO is a complete answer: the UMD
        // gets a usable window with no MAP_BLOB packet and no scheduler drain
        // to learn when the packet ran.  The control queue is FIFO, so the
        // acknowledgement also proves this blob's CREATE_BLOB was processed --
        // a ring command may name the res_id as soon as this returns.
        //
        // Only a created blob can be mapped; the UMD's RES_INFO retry loop
        // spins here until the create it issued has been queued.
        if (pMapDevice != NULL && m_Blob.Created && !m_Blob.Mapped &&
            !MapBlobSyncLocked(pMapDevice))
        {
            // The UMD would otherwise write into an unbacked BAR window.
            DbgPrint(TRACE_LEVEL_ERROR,
                     ("%s res_id=%d host map failed -- failing RES_INFO\n", __FUNCTION__, m_Id));
            return STATUS_DEVICE_NOT_READY;
        }
    }
    else
    {
        resInfo->UserVa = 0;
    }

    resInfo->Id = m_Id;
    resInfo->Size = m_Size;
    if (m_IsBlob)
    {
        resInfo->IsBlob = TRUE;
        resInfo->IsCreated = m_Blob.Created;
        resInfo->InfoValid = m_Blob.InfoValid;
        resInfo->BlobMem = m_Blob.Options.blob_mem;
        resInfo->BlobId = m_Blob.Options.blob_id;
        resInfo->Info = m_Blob.Info;
    }
    else
    {
        resInfo->IsBlob = FALSE;
    }

    return STATUS_SUCCESS;
}

NTSTATUS VioGpuAllocation::EscapeReleaseView()
{
    PAGED_CODE();
    auto lock_guard = LockGuard();
    PEPROCESS self = PsGetCurrentProcess();
    KmdShmemMapping **link = &m_KmdShmem.Maps;
    while (*link && (*link)->Process != self)
        link = &(*link)->Next;
    KmdShmemMapping *view = *link;
    if (!view || !view->References)
        return STATUS_INVALID_PARAMETER;

    if (--view->References == 0 && !view->Legacy)
    {
        *link = view->Next;
        MmUnmapLockedPages(view->UserVa, view->Mdl);
        IoFreeMdl(view->Mdl);
        ObDereferenceObject(view->Process);
        ExFreePoolWithTag(view, VIOGPUTAG);
    }
    return STATUS_SUCCESS;
}

// Release the KMD-owned BAR window of a live mappable blob: the reverse of
// the placement EscapeResourceInfo performs, with the blob and its host
// memory untouched.  Ordering mirrors the destructor: user VAs come down
// first, then the host unmap is queued, then the window returns to
// ShmemAlloc -- the control queue is FIFO, so a later blob MAP_BLOB'd into
// the recycled window reaches the host after this one's unmap.  The next
// EscapeResourceInfo re-places the blob and builds a fresh mapping.
NTSTATUS VioGpuAllocation::EscapeReleaseWindow(VioGpuDevice *pDevice)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s res_id=%d\n", __FUNCTION__, m_Id));

    auto lock_guard = LockGuard();

    if (!m_IsBlob || !IsMappable())
    {
        return STATUS_INVALID_PARAMETER;
    }
    if (!m_KmdShmem.Placed)
    {
        // Nothing to release; idempotent so the UMD's bookkeeping may
        // trail a racing destroy.
        return STATUS_SUCCESS;
    }

    if (m_BarBltWidth)
        return STATUS_DEVICE_BUSY;

    // The window backs every process's mapping of this blob, so it can only
    // come down while the caller is the sole live mapper -- tearing it out
    // from under another process would leave that process reading an
    // unbacked BAR range.  Mappings of exited processes were already
    // reclaimed by the OS and only their bookkeeping remains.
    PEPROCESS self = PsGetCurrentProcess();
    for (KmdShmemMapping *m = m_KmdShmem.Maps; m != NULL; m = m->Next)
    {
        if (m->References || (m->Process != self && PsGetProcessExitStatus(m->Process) == STATUS_PENDING))
        {
            DbgPrint(TRACE_LEVEL_WARNING,
                     ("%s res_id=%d window busy in another process\n", __FUNCTION__, m_Id));
            return STATUS_DEVICE_BUSY;
        }
    }

    for (KmdShmemMapping *m = m_KmdShmem.Maps; m != NULL;)
    {
        KmdShmemMapping *next = m->Next;
        if (m->UserVa != NULL && m->Process == self)
        {
            MmUnmapLockedPages(m->UserVa, m->Mdl);
        }
        // Exited processes: the OS reclaimed their user VAs.  No
        // MmUnlockPages either way: the PFN array was hand-built over the
        // BAR range (see EscapeResourceInfo).
        IoFreeMdl(m->Mdl);
        ObDereferenceObject(m->Process);
        ExFreePoolWithTag(m, VIOGPUTAG);
        m = next;
    }
    m_KmdShmem.Maps = NULL;

    // The host must ACKNOWLEDGE the unmap before the window is recycled:
    // once ShmemFree hands the offset out, the next blob is mapped there,
    // and a still-live host mapping would alias it (the plain queued unmap
    // can be dropped silently on a full virtqueue).  The ctx comes from
    // the caller's device binding, as the by-id unmap packet path uses.
    if (m_Blob.Mapped)
    {
        UINT ctxId = 0;
        auto pEntry = Find(pDevice);
        if (pEntry != nullptr)
        {
            ctxId = pEntry->value.GetCtxId();
        }
        if (m_Id != 0 && !m_adapter->ctrlQueue.ResourceUnmapBlobSync(m_Id, ctxId))
        {
            // Host mapping still live: keep the window.  The user
            // mappings are gone; the next RES_INFO rebuilds one over the
            // unchanged placement.
            DbgPrint(TRACE_LEVEL_ERROR,
                     ("%s res_id=%d host unmap failed; window kept\n", __FUNCTION__, m_Id));
            return STATUS_UNSUCCESSFUL;
        }
        m_Blob.Mapped = FALSE;
    }

    m_adapter->ShmemFree(m_Blob.MapOffset, m_KmdShmem.MapSize);
    m_KmdShmem.Placed = FALSE;
    return STATUS_SUCCESS;
}

LinkedList<VioGpuDeviceAllocation>::Entry *VioGpuAllocation::Find(VioGpuDevice *pDevice)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s\n", __FUNCTION__));

    return m_DeviceAllocations.find([pDevice](VioGpuDeviceAllocation *pDeviceAllocation) [[msvc::forceinline]]
    {
        return pDeviceAllocation->GetDevice() == pDevice;
    });
}

BOOLEAN VioGpuAllocation::IsOpenOn(VioGpuDevice *pDevice)
{
    PAGED_CODE();

    if (pDevice == NULL)
    {
        return FALSE;
    }
    auto lock_guard = LockGuard();
    return Find(pDevice) != nullptr;
}

BOOLEAN VioGpuAllocation::IsOpenInProcess(PEPROCESS process)
{
    PAGED_CODE();
    auto lock_guard = LockGuard();
    return m_DeviceAllocations.find([process](VioGpuDeviceAllocation *binding) [[msvc::forceinline]]
    {
        return binding->GetDevice()->GetProcess() == process;
    }) != nullptr;
}

VioGpuDeviceAllocation *VioGpuAllocation::Open(VioGpuDevice *pDevice)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--> %s alloc=%p\n", __FUNCTION__, this));
    auto lock_guard = LockGuard();

    auto pEntry = Find(pDevice);
    if (pEntry == nullptr)
    {
        m_DeviceAllocations.emplace_back(pDevice, this);
        pEntry = m_DeviceAllocations.back();
        if (pEntry != nullptr)
        {
            AddRef(); // vgpu: released in Close when this entry goes (see Close)
        }
    }
    else
    {
        pEntry->value.Ref();
    }

    if (pEntry == nullptr)
    {
        VioGpuDbgBreak();
    }

    VioGpuDeviceAllocation *pDeviceAllocation = &pEntry->value;
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--> %s alloc=%p devalloc=%p ref=%lld dev=%p\n", __FUNCTION__, this, pDeviceAllocation, pDeviceAllocation->GetRef(), pDeviceAllocation->GetDevice()));

    return pDeviceAllocation;
}

// Returns TRUE when the device's entry was removed (its parent reference must then be dropped).
BOOLEAN VioGpuAllocation::CloseEntry(VioGpuDeviceAllocation *pDeviceAllocation)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--> %s alloc=%p devalloc=%p ref=%lld dev=%p\n", __FUNCTION__, this, pDeviceAllocation, pDeviceAllocation->GetRef(), pDeviceAllocation->GetDevice()));

    auto lock_guard = LockGuard();

    auto pEntry = Find(pDeviceAllocation->GetDevice());
    if (pEntry == nullptr)
    {
        // Stale close: dxgkrnl tears down a device-allocation whose list
        // entry is already gone, which happens at process exit.
        // Dereferencing the NULL entry bugchecks 0x3B in
        // VioGpuDeviceAllocation::Unref, so log and bail; the object is
        // leaked rather than double-freed.
        DbgPrint(TRACE_LEVEL_ERROR,
                 ("%s STALE close alloc=%p devalloc=%p dev=%p entry=NULL\n", __FUNCTION__, this, pDeviceAllocation,
                  pDeviceAllocation->GetDevice()));
        VioGpuDbgBreak();
        return FALSE;
    }
    if (&pEntry->value != pDeviceAllocation)
    {
        // A pointer mismatch is normal operation: an allocation opened
        // more than once on a device closes with a different devalloc
        // pointer than the list entry.  Unref the FOUND entry -- bailing
        // out here instead leaks every such close and wedges the 1.3
        // desktop black.
        DbgPrint(TRACE_LEVEL_VERBOSE,
                 ("%s devalloc mismatch alloc=%p devalloc=%p entry=%p\n", __FUNCTION__, this, pDeviceAllocation,
                  &pEntry->value));
        VioGpuDbgBreak();
    }

    if (pEntry->value.Unref())
    {
        DbgPrint(TRACE_LEVEL_VERBOSE, ("<--> %s alloc=%p removing devalloc=%p size=%zu\n", __FUNCTION__, this, &pEntry->value, m_DeviceAllocations.size()));
        // Retire the open's KMT-handle binding only when the last ref
        // drops (WDDM2 GetHandleData fallback).
        if (pEntry->value.m_hKmtAllocation != 0)
        {
            m_adapter->KmtMapRemove(pEntry->value.m_hKmtAllocation, this);
            pEntry->value.m_hKmtAllocation = 0;
        }
        UnmapBlobLocked(pEntry->value.GetCtxId(), NULL, NULL);
        m_DeviceAllocations.remove(pEntry);
        return TRUE;
    }
    return FALSE;
}

void VioGpuAllocation::Close(VioGpuDeviceAllocation *pDeviceAllocation)
{
    PAGED_CODE();
    // vgpu: every device entry holds a reference on this allocation (taken in
    // Open), so a DestroyAllocation that runs before a device's CloseAllocation
    // (adapter stop / shared allocations across processes) can no longer free
    // the entry under that device -- bugcheck 0x50 in VioGpu3DCloseAllocation.
    // Dropped outside the allocation lock: it may delete this.
    if (CloseEntry(pDeviceAllocation))
    {
        Release();
    }
}


PAGED_CODE_SEG_END
