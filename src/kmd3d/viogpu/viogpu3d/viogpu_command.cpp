#include "viogpu_command.h"
#include "viogpu_device.h"
#include "viogpu_adapter.h"
#include "baseobj.h"

// Declared only in ntifs.h, which cannot coexist with the ntddk.h this
// display miniport pulls in.
extern "C" NTSYSAPI ULONG NTAPI RtlRandomEx(_Inout_ PULONG Seed);

#pragma code_seg(push)
#pragma code_seg()

VioGpuCommand::VioGpuCommand(VioGpuAdapter *adapter)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    m_pAdapter = adapter;
    m_pCommander = &adapter->commander;
    m_pDevice = NULL;

    m_FenceId = 0;
    m_NodeOrdinal = 0;
    m_EngineOrdinal = 0;
    m_NullRendering = FALSE;
    m_KmdAuthored = FALSE;
    m_pendingCallbacks = 0;
    m_notified = 0;
    m_RingFenceStatus = STATUS_SUCCESS;
    m_pDmaBuffer = NULL;
    m_pCommand = NULL;
    m_pEnd = NULL;
    m_privBodyCopy = NULL;
    m_privBodySize = 0;
    m_StampEntry.Flink = NULL;
    m_StampEntry.Blink = NULL;
    m_Cookie = 0;
    m_pStampDevice = NULL;
    m_Stamped = FALSE;
    m_MFenceKva = NULL;
    m_MFencePhys = 0;
    m_MFenceValue = 0;

    m_allocations = NULL;
    m_allocationsLength = 0;

    list_entry.Blink = NULL;
    list_entry.Flink = NULL;
};

VioGpuCommand::~VioGpuCommand()
{
    // Tripping this means a cmd was freed while a queue completion
    // callback was still going to dereference `this`. In the current
    // code the only delete path is Run() -> `end:`, reached only when
    // the body is fully drained and the last submit's callback has
    // already fired and re-queued the cmd onto the running list --
    // so the count must be zero. A future caller that frees the cmd
    // from a different path (an error tearing down a partially-
    // submitted command) would need to wait for outstanding callbacks
    // first.
    LONG pending = m_pendingCallbacks;
    if (pending != 0)
    {
        DbgPrint(TRACE_LEVEL_FATAL,
                 ("%s cmd=%p destroyed with %d outstanding callbacks\n",
                  __FUNCTION__, this, pending));
        ASSERT(pending == 0);
    }

    if (m_privBodyCopy)
    {
        delete[] m_privBodyCopy;
        m_privBodyCopy = NULL;
    }

    VioGpuBltShadow::Free(m_BltShadow);
    if (m_BarBltSource)
    {
        m_BarBltSource->CompleteBarBltLease();
        m_BarBltSource->Release();
    }
    m_pCommander->Unstamp(this);
}

void VioGpuCommand::AddPending()
{
    InterlockedIncrement(&m_pendingCallbacks);
}

LONG VioGpuCommand::DropPending()
{
    LONG remaining = InterlockedDecrement(&m_pendingCallbacks);
    if (remaining < 0)
    {
        DbgPrint(TRACE_LEVEL_ERROR,
                 ("%s cmd=%p pending underflow %d\n",
                  __FUNCTION__, this, remaining));
        InterlockedExchange(&m_pendingCallbacks, 0);
        return 0;
    }
    return remaining;
}

void VioGpuCommand::PrepareSubmit(const DXGKARG_SUBMITCOMMAND *pSubmitCommand)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s", __FUNCTION__));

    m_FenceId = pSubmitCommand->SubmissionFenceId;
    m_NodeOrdinal = pSubmitCommand->NodeOrdinal;
    m_EngineOrdinal = pSubmitCommand->EngineOrdinal;
    if (m_BltTiming.BuildQpc)
        m_BltTiming.SubmitQpc = KeQueryPerformanceCounter(NULL).QuadPart;
    // dxgkrnl still routes some contexts (GDI/system, and any context created
    // without virtual addressing) through this non-virtual DDI, but under
    // GpuMmu the build-time CPU mapping behind m_pDmaBuffer is not guaranteed
    // to outlive the build call -- the commander worker dereferencing it later
    // faults on an unmapped VA.  Every builder mirrors its body into the
    // packet private data, so take the body from there and never touch the raw
    // VA; a packet with no mirror completes fence-only.
    RecoverMirroredBody(pSubmitCommand->pDmaBufferPrivateData,
                        pSubmitCommand->DmaBufferPrivateDataSize);
    m_pDevice = VioGpuDevice::FromHandle(pSubmitCommand->hContext);

    // Capture the only submit flag we react to. Paging / ContextSwitch /
    // Flip can legitimately arrive with an empty DMA range; Run() falls
    // through to the fence-completion arm in that case, so they need
    // no special handling. NullRendering does need to short-circuit so
    // the runtime's submission-overhead profiling does not actually
    // execute the body.
    m_NullRendering = pSubmitCommand->Flags.NullRendering ? TRUE : FALSE;
}

void VioGpuCommand::MirrorBody(void *priv, ULONG privSize, const void *body, SIZE_T size)
{
    if (priv && privSize >= sizeof(VIOGPU_DMA_PRIVATE))
    {
        VIOGPU_DMA_PRIVATE *p = (VIOGPU_DMA_PRIVATE *)priv;
        p->bodySize = (ULONG)size;
        if (body && size != 0 && size <= VIOGPU_DMA_PRIV_BODY_MAX)
        {
            RtlCopyMemory(p->body, body, size);
        }
    }
    // A body larger than the mirror window cannot ride the packet private
    // data, which only recorded its size; capture a heap copy now, while the
    // build-time DMA buffer is still CPU-valid, so the submit phase can still
    // execute it.
    if (size > VIOGPU_DMA_PRIV_BODY_MAX && body && !m_privBodyCopy)
    {
        m_privBodyCopy = new (NonPagedPoolNx) UCHAR[size];
        if (m_privBodyCopy)
        {
            m_privBodySize = size;
            RtlCopyMemory(m_privBodyCopy, body, size);
        }
        else
        {
            DbgPrint(TRACE_LEVEL_ERROR,
                     ("%s OOM capturing %Iu-byte oversized body; submit will be fence-only\n",
                      __FUNCTION__, size));
        }
    }
}

// The body arrives one of two ways:
//  1. Within the mirror window, carried in VIOGPU_DMA_PRIVATE, which is only
//     valid during the submit call: copy it to a heap buffer Run() executes
//     later.  Works for a resubmission's fresh command too.
//  2. Oversized: MirrorBody already captured it on this command at build time,
//     so execute that.  A resubmission gets a fresh command with no capture
//     and has no way to recover it, so it completes fence-only.
// Neither present means a genuinely empty packet (flips, paging).
void VioGpuCommand::RecoverMirroredBody(const void *pPrivateData, ULONG privateDataSize)
{
    m_pCommand = NULL;
    m_pEnd = NULL;

    const VIOGPU_DMA_PRIVATE *priv = (const VIOGPU_DMA_PRIVATE *)pPrivateData;
    const BOOLEAN haveMirror = priv && privateDataSize >= sizeof(VIOGPU_DMA_PRIVATE) &&
                               priv->magic == VIOGPU_DMA_PRIV_MAGIC;
    if (haveMirror && priv->bodySize != 0 && priv->bodySize <= VIOGPU_DMA_PRIV_BODY_MAX)
    {
        // m_privBodyCopy is unused for in-window bodies (only oversized
        // captures populate it at build), so allocating it here is safe; a
        // leftover copy is from an earlier submit of this same command
        // (Discard -> resubmit) and is replaced.
        if (m_privBodyCopy)
        {
            delete[] m_privBodyCopy;
            m_privBodyCopy = NULL;
            m_privBodySize = 0;
        }
        m_privBodyCopy = new (NonPagedPoolNx) UCHAR[priv->bodySize];
        if (m_privBodyCopy)
        {
            m_privBodySize = priv->bodySize;
            RtlCopyMemory(m_privBodyCopy, priv->body, priv->bodySize);
            m_pCommand = (char *)m_privBodyCopy;
            m_pEnd = m_pCommand + priv->bodySize;
        }
        else
        {
            if (priv->bodySize >= sizeof(VIOGPU_COMMAND_HDR) &&
                reinterpret_cast<const VIOGPU_COMMAND_HDR *>(priv->body)->type == VIOGPU_CMD_RING_FENCE)
            {
                m_RingFenceStatus = STATUS_INSUFFICIENT_RESOURCES;
                return;
            }
            DbgPrint(TRACE_LEVEL_ERROR,
                     ("%s fence_id=%d OOM copying %u-byte mirrored body; completing fence-only\n",
                      __FUNCTION__, m_FenceId, priv->bodySize));
        }
    }
    else if (haveMirror && priv->bodySize > VIOGPU_DMA_PRIV_BODY_MAX)
    {
        if (m_privBodyCopy && m_privBodySize == priv->bodySize)
        {
            m_pCommand = (char *)m_privBodyCopy;
            m_pEnd = m_pCommand + m_privBodySize;
        }
        else
        {
            // No build-time capture (resubmission of an oversized body, or
            // the capture OOM'd): the body cannot be recovered here.
            DbgPrint(TRACE_LEVEL_WARNING,
                     ("%s fence_id=%d oversized body (%u bytes) with no capture; fence-only\n",
                      __FUNCTION__, m_FenceId, priv->bodySize));
        }
    }
}

void VioGpuCommand::PrepareSubmitVirtual(const DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s", __FUNCTION__));

    m_FenceId = pSubmitCommand->SubmissionFenceId;
    m_NodeOrdinal = pSubmitCommand->NodeOrdinal;
    m_EngineOrdinal = pSubmitCommand->EngineOrdinal;
    if (m_BltTiming.BuildQpc)
        m_BltTiming.SubmitQpc = KeQueryPerformanceCounter(NULL).QuadPart;

    // DmaBufferVirtualAddress is a GPU virtual address, not a CPU-mappable
    // pointer, so the body rides the private-data mirror.
    RecoverMirroredBody(pSubmitCommand->pDmaBufferPrivateData,
                        pSubmitCommand->DmaBufferPrivateDataSize);

    m_pDevice = VioGpuDevice::FromHandle(pSubmitCommand->hContext);
    m_NullRendering = pSubmitCommand->Flags.NullRendering ? TRUE : FALSE;
}

#pragma code_seg(pop)

PAGED_CODE_SEG_BEGIN

void VioGpuCommand::Run()
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    if (m_NullRendering)
    {
        // The runtime asked us to simulate insertion of the DMA buffer
        // without executing its body. Skip straight to the fence
        // completion at `end:` so the submission is timed without the
        // host running anything.
        DbgPrint(TRACE_LEVEL_VERBOSE,
                 ("<---> %s fence_id=%d NullRendering: skipping body\n",
                  __FUNCTION__, m_FenceId));
        goto end;
    }

    if (m_BarBltSource && !m_BarWaitStarted)
    {
        m_BarWaitStarted = TRUE;
        const ULONGLONG token = m_BarBltSource->BarWriteToken();
        if (token)
        {
            AddPending();
            m_pCommander->ParkTerminalWait(this, VioGpuCommander::ParkedWait::BarWrite);
            m_pAdapter->GateConsume(token, BarWriteCb, this, m_FenceId, m_BarBltSource->BarWriteOwner());
            return;
        }
        m_BarWriteReady = TRUE;
    }

    if (m_MFenceKva != NULL)
    {
        // Deferred monitored-fence signal (see SetMFenceWrite): register the
        // write on the adapter's defer list and fall through.  The packet
        // completes on its normal schedule -- parking it instead would hold
        // the commander's only running slot across a full CPU-GPU round trip,
        // making every GPU-path Signal a pipeline barrier -- and the value is
        // published when the completion watermark reaches this fence id.
        volatile UINT64 *kva = m_MFenceKva;
        ULONGLONG phys = m_MFencePhys;
        UINT64 value = m_MFenceValue;
        m_MFenceKva = NULL;
        m_MFencePhys = 0;
        m_pAdapter->MFenceDeferOrWrite(m_NodeOrdinal, m_FenceId, kva, phys, value);
    }

    while (m_pCommand < m_pEnd)
    {
        // The body is a user-mode-authored stream (the D3D12 UMD builds
        // VIOGPU_DMA_PRIVATE itself), so every header and its declared
        // size must be bounded against the buffer before use -- an
        // unchecked cmdHdr->size would read past the mirrored copy and
        // ship kernel pool bytes to the host.
        if ((size_t)(m_pEnd - m_pCommand) < sizeof(VIOGPU_COMMAND_HDR))
        {
            DbgPrint(TRACE_LEVEL_ERROR,
                     ("%s fence_id=%d truncated command header (%Iu bytes left)\n",
                      __FUNCTION__, m_FenceId, (size_t)(m_pEnd - m_pCommand)));
            goto end;
        }

        VIOGPU_COMMAND_HDR *cmdHdr = (VIOGPU_COMMAND_HDR *)m_pCommand;
        m_pCommand += sizeof(VIOGPU_COMMAND_HDR);

        if (cmdHdr->size > (size_t)(m_pEnd - m_pCommand))
        {
            if (cmdHdr->type == VIOGPU_CMD_RING_FENCE)
                m_RingFenceStatus = STATUS_INVALID_PARAMETER;
            DbgPrint(TRACE_LEVEL_ERROR,
                     ("%s fence_id=%d command body size=%u exceeds %Iu bytes left\n",
                      __FUNCTION__, m_FenceId, cmdHdr->size,
                      (size_t)(m_pEnd - m_pCommand)));
            goto end;
        }

        void *cmdBody = m_pCommand;
        m_pCommand += cmdHdr->size;

        DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s fence_id=%d running command=%d\n", __FUNCTION__, m_FenceId, cmdHdr->type));

        switch (cmdHdr->type)
        {
            case VIOGPU_CMD_RING_FENCE:
                {
                    if (!g_VioGpuRingFenceEnabled || !m_pDevice ||
                        m_pDevice->m_Context.IsEmpty() ||
                        m_pDevice->m_Context.GetCapset() != VIRTIO_GPU_CAPSET_VENUS ||
                        m_pCommand != m_pEnd || cmdHdr->flags != 0 ||
                        cmdHdr->ring_idx == 0 || cmdHdr->ring_idx >= 64 ||
                        cmdHdr->size == 0 || cmdHdr->size > VIOGPU_RING_FENCE_PAYLOAD_SIZE)
                    {
                        m_RingFenceStatus = STATUS_INVALID_PARAMETER;
                        goto end;
                    }

                    PBYTE commands = new (NonPagedPoolNx) BYTE[cmdHdr->size];
                    if (!commands)
                    {
                        m_RingFenceStatus = STATUS_INSUFFICIENT_RESOURCES;
                        goto end;
                    }
                    RtlCopyMemory(commands, cmdBody, cmdHdr->size);
                    AddPending();
                    if (!m_pAdapter->ctrlQueue.SubmitCommand(commands, cmdHdr->size,
                                                             m_pDevice->m_Context.GetId(), TRUE,
                                                             cmdHdr->ring_idx, QueueRingFenceCb, this))
                    {
                        delete[] commands;
                        DropPending();
                        m_RingFenceStatus = STATUS_INSUFFICIENT_RESOURCES;
                        goto end;
                    }
                    m_pCommander->ParkTerminalWait(this, VioGpuCommander::ParkedWait::RingFence);
                    return;
                }

            case VIOGPU_CMD_SUBMIT:
                {
                    PBYTE submitCmd = new (NonPagedPoolNx) BYTE[cmdHdr->size];
                    if (!submitCmd)
                    {
                        DbgPrint(TRACE_LEVEL_ERROR,
                                 ("%s fence_id=%d OOM allocating submit buffer (size=%u); skipping command\n",
                                  __FUNCTION__,
                                  m_FenceId,
                                  cmdHdr->size));
                        // A preceding ring submit may have deferred its kick
                        // to this command; flush before bailing.
                        m_pAdapter->ctrlQueue.FlushKick();
                        goto end;
                    }
                    RtlCopyMemory(submitCmd, cmdBody, cmdHdr->size);

                    if ((cmdHdr->flags & VIOGPU_EXECBUF_RING_IDX) != 0 && cmdHdr->ring_idx != 0)
                    {
                        // Ring-fenced submit: the host defers its virtio
                        // response until the ring's ARM wire-command decodes
                        // (npt event pairing), and the ARM travels THIS
                        // commander -- holding the only running slot on that
                        // response deadlocks the moment a ring's first fence
                        // beats its first ARM (dxgkrnl then TDRs the engine).
                        // The event ring is the real synchronization for
                        // ring-fenced work, so submit fire-and-forget (the
                        // response DPC auto-releases the vbuf and frees the
                        // body) and complete the packet on its normal
                        // schedule.  Ctrl-queue FIFO keeps host-side order.
                        //
                        // Kick batching: when the NEXT command in this body is
                        // another ring-fenced submit, defer the virtqueue
                        // notify to it -- one MMIO VM exit covers the run of
                        // consecutive submits instead of one per command.
                        // Safe only across this fire-and-forget arm: every
                        // other command type either kicks itself or parks
                        // without further virtio traffic, so the run always
                        // ends in a kicking submit (and QueueBuffer's failure
                        // paths kick unconditionally).
                        BOOLEAN nextIsRingSubmit = FALSE;
                        if ((size_t)(m_pEnd - m_pCommand) >= sizeof(VIOGPU_COMMAND_HDR))
                        {
                            const VIOGPU_COMMAND_HDR *nextHdr = (const VIOGPU_COMMAND_HDR *)m_pCommand;
                            nextIsRingSubmit = nextHdr->type == VIOGPU_CMD_SUBMIT &&
                                               (nextHdr->flags & VIOGPU_EXECBUF_RING_IDX) != 0 &&
                                               nextHdr->ring_idx != 0 &&
                                               nextHdr->size <= (size_t)(m_pEnd - m_pCommand) - sizeof(VIOGPU_COMMAND_HDR);
                        }
                        if (!m_pAdapter->ctrlQueue.SubmitCommand(submitCmd,
                                                                 cmdHdr->size,
                                                                 (cmdHdr->flags & VIOGPU_EXECBUF_VIRGL) != 0 ? m_pDevice->m_Virgl.GetId() : m_pDevice->m_Context.GetId(),
                                                                 TRUE,
                                                                 cmdHdr->ring_idx,
                                                                 NULL,
                                                                 NULL,
                                                                 /*kick*/ !nextIsRingSubmit))
                        {
                            DbgPrint(TRACE_LEVEL_ERROR,
                                     ("%s fence_id=%d ring submit not queued (size=%u)\n",
                                      __FUNCTION__, m_FenceId, cmdHdr->size));
                            delete[] submitCmd;
                            // This submit was supposed to carry the deferred
                            // kick for its predecessors; flush so they are
                            // not stranded in the avail ring un-notified.
                            m_pAdapter->ctrlQueue.FlushKick();
                        }
                        break;
                    }

                    AddPending();
                    if (!m_pAdapter->ctrlQueue.SubmitCommand(submitCmd,
                                                             cmdHdr->size,
                                                             (cmdHdr->flags & VIOGPU_EXECBUF_VIRGL) != 0 ? m_pDevice->m_Virgl.GetId() : m_pDevice->m_Context.GetId(),
                                                             (cmdHdr->flags & VIOGPU_EXECBUF_RING_IDX) != 0,
                                                             cmdHdr->ring_idx,
                                                             VioGpuCommand::QueueRunningCb,
                                                             this))
                    {
                        // The command never reached the queue, so it never took
                        // ownership of the body and QueueRunningCb will not
                        // fire.  Leaving the count raised strands this fence id
                        // below the completion watermark for good.
                        DbgPrint(TRACE_LEVEL_ERROR,
                                 ("%s fence_id=%d submit not queued (size=%u)\n",
                                  __FUNCTION__, m_FenceId, cmdHdr->size));
                        delete[] submitCmd;
                        if (DropPending() == 0)
                        {
                            goto end;
                        }
                    }
                    return;
                }

            case VIOGPU_CMD_GATE:
                {
                    // Monitored-fence gate: park this packet's DMA completion
                    // until the VIOGPU_ARM_GATE token fires at real GPU
                    // completion.  Never touches virtio; same requeue contract
                    // as SUBMIT.
                    if (cmdHdr->size < sizeof(ULONGLONG))
                    {
                        DbgPrint(TRACE_LEVEL_ERROR,
                                 ("%s fence_id=%d GATE with short body (%u)\n",
                                  __FUNCTION__, m_FenceId, cmdHdr->size));
                        break;
                    }
                    ULONGLONG token;
                    RtlCopyMemory(&token, cmdBody, sizeof(token));
                    AddPending();
                    m_pCommander->ParkTerminalWait(this, VioGpuCommander::ParkedWait::ContextGate);
                    m_pAdapter->GateConsume(token, VioGpuCommand::QueueRunningCb, this, m_FenceId);
                    return;
                }

            case VIOGPU_CMD_PRESENT_WAIT:
                {
                    // Packet-gated flip present: park this packet's DMA
                    // completion until the present-fence token retires at
                    // real host-GPU completion (KMD-authored body, see
                    // VioGpuDevice::Present).  Never touches virtio; same
                    // requeue contract as GATE.
                    if (!m_KmdAuthored)
                    {
                        DbgPrint(TRACE_LEVEL_ERROR,
                                 ("%s fence_id=%d PRESENT_WAIT in a UMD-authored body; ignored\n",
                                  __FUNCTION__, m_FenceId));
                        break;
                    }
                    if (cmdHdr->size < sizeof(ULONGLONG))
                    {
                        DbgPrint(TRACE_LEVEL_ERROR,
                                 ("%s fence_id=%d PRESENT_WAIT with short body (%u)\n",
                                  __FUNCTION__, m_FenceId, cmdHdr->size));
                        break;
                    }
                    ULONGLONG token;
                    RtlCopyMemory(&token, cmdBody, sizeof(token));
                    AddPending();
                    m_pCommander->ParkTerminalWait(this);
                    m_pAdapter->PresentWaitConsume(token, VioGpuCommand::QueueRunningCb, this, m_FenceId);
                    return;
                }

            case VIOGPU_CMD_TRANSFER_TO_HOST:
            case VIOGPU_CMD_TRANSFER_FROM_HOST:
                {
                    if (cmdHdr->size < sizeof(VIOGPU_TRANSFER_CMD))
                    {
                        DbgPrint(TRACE_LEVEL_ERROR,
                                 ("%s fence_id=%d TRANSFER with short body (%u)\n",
                                  __FUNCTION__, m_FenceId, cmdHdr->size));
                        goto end;
                    }
                    VIOGPU_TRANSFER_CMD *transferCmd = (VIOGPU_TRANSFER_CMD *)cmdBody;

                    AddPending();
                    if (!m_pAdapter->ctrlQueue.TransferHostCmd(cmdHdr->type == VIOGPU_CMD_TRANSFER_TO_HOST,
                                                               (cmdHdr->flags & VIOGPU_EXECBUF_VIRGL) != 0 ? m_pDevice->m_Virgl.GetId() : m_pDevice->m_Context.GetId(),
                                                               false,
                                                               0,
                                                               transferCmd,
                                                               VioGpuCommand::QueueRunningCb,
                                                               this))
                    {
                        // See VIOGPU_CMD_SUBMIT: no callback will re-enter
                        // Run(), so the fence has to be retired here.
                        DbgPrint(TRACE_LEVEL_ERROR,
                                 ("%s fence_id=%d transfer not queued res_id=%d\n",
                                  __FUNCTION__, m_FenceId, transferCmd->res_id));
                        if (DropPending() == 0)
                        {
                            goto end;
                        }
                    }
                    return;
                }

            case VIOGPU_CMD_MAP_BLOB_BY_ID:
            case VIOGPU_CMD_UNMAP_BLOB_BY_ID:
                {
                    // Virtual contexts carry no allocation list, so the UMD
                    // names the blob by res_id; resolve through the adapter's
                    // open-time bindings.  Both directions route through the
                    // allocation rather than the queue because
                    // VioGpuAllocation::MapBlob/UnmapBlob own m_Blob.Mapped:
                    // a mapping torn down behind that flag makes the next map
                    // short-circuit as already mapped, leaving the UMD reading
                    // and writing a BAR window the host no longer backs.  A
                    // stale host mapping over a segment range VidMm has freed
                    // also poisons the next blob placed in the reused range.
                    const BOOLEAN mapping = (cmdHdr->type == VIOGPU_CMD_MAP_BLOB_BY_ID);
                    const UINT *res_ids = (const UINT *)cmdBody;
                    const size_t count = cmdHdr->size / sizeof(UINT);

                    AddPending();
                    for (size_t i = 0; i < count; i++)
                    {
                        if (!res_ids[i])
                        {
                            continue;
                        }
                        VioGpuAllocation *allocation = m_pAdapter->AllocationByResIdRef(res_ids[i]);
                        if (allocation == NULL)
                        {
                            DbgPrint(TRACE_LEVEL_ERROR,
                                     ("<---> %s fence_id=%d %s unknown res_id=%d\n",
                                      __FUNCTION__, m_FenceId,
                                      mapping ? "MAP_BLOB_BY_ID" : "UNMAP_BLOB_BY_ID", res_ids[i]));
                            continue;
                        }
                        // The res_id is unvalidated UMD payload and the binding
                        // table spans every process: only a blob this device has
                        // open may be mapped or unmapped, as for the RES_* escapes.
                        if (!allocation->IsOpenOn(m_pDevice) || !allocation->IsMappable())
                        {
                            DbgPrint(TRACE_LEVEL_ERROR,
                                     ("<---> %s fence_id=%d %s res_id=%d not a mappable blob open on this device\n",
                                      __FUNCTION__, m_FenceId,
                                      mapping ? "MAP_BLOB_BY_ID" : "UNMAP_BLOB_BY_ID", res_ids[i]));
                            allocation->Release();
                            continue;
                        }
                        UINT ctxId = m_pDevice->m_Context.GetId();
                        AddPending();
                        BOOLEAN issued = mapping
                                             ? allocation->MapBlob(ctxId, VioGpuCommand::QueueRunningCb, this)
                                             : allocation->UnmapBlob(ctxId, VioGpuCommand::QueueRunningCb, this);
                        DbgPrint(TRACE_LEVEL_VERBOSE,
                                 ("<---> %s fence_id=%d %s blob res_id=%d issued=%d\n",
                                  __FUNCTION__, m_FenceId,
                                  mapping ? "map-by-id" : "unmap-by-id", res_ids[i], issued));
                        if (!issued)
                        {
                            DropPending();
                        }
                        allocation->Release();
                    }
                    if (DropPending() == 0)
                    {
                        break;
                    }
                    return;
                }

            case VIOGPU_CMD_MAP_BLOB:
            case VIOGPU_CMD_UNMAP_BLOB:
                {
                    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s fence_id=%d running map/unmap blob, curr=%p, end=%p\n", __FUNCTION__, m_FenceId, m_pCommand, m_pEnd));

                    const BOOLEAN isMap = (cmdHdr->type == VIOGPU_CMD_MAP_BLOB);
                    ULONG *map_idx = (ULONG *)cmdBody;

                    size_t num_maps = cmdHdr->size / sizeof(ULONG);

                    // Validate every index -- bounds, non-NULL, blob, and
                    // mappability -- before issuing anything. Doing the
                    // mappability check here (rather than in the issue loop)
                    // keeps the issue loop free of any early exit that could
                    // leave host ops in flight while we jump to `end:`.
                    BOOLEAN valid = TRUE;
                    for (size_t i = 0; i < num_maps; i++) {
                        if (map_idx[i] >= m_allocationsLength)
                        {
                            DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s fence_id=%d map/unmap blob %d: invalid index=%u\n", __FUNCTION__, m_FenceId, i, map_idx[i]));
                            valid = FALSE; break;
                        }
                        VioGpuAllocation *a = m_allocations[map_idx[i]];
                        if (a == NULL)
                        {
                            DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s fence_id=%d map/unmap blob %d: allocation %d is NULL\n", __FUNCTION__, m_FenceId, i, map_idx[i]));
                            valid = FALSE; break;
                        }
                        if (!a->IsBlob())
                        {
                            DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s fence_id=%d map/unmap blob %d: allocation %d is not blob\n", __FUNCTION__, m_FenceId, i, map_idx[i]));
                            valid = FALSE; break;
                        }
                        if (!a->IsMappable())
                        {
                            DbgPrint(TRACE_LEVEL_ERROR, ("<---> %s fence_id=%d res_id=%d cannot map unmappable blob (flags=%d)\n", __FUNCTION__, m_FenceId, a->GetId(), a->m_Blob.Options.blob_flags));
                            valid = FALSE; break;
                        }
                    }
                    if (!valid)
                        goto end;

                    // Issue each map/unmap that actually changes state, every
                    // one carrying QueueRunningCb. A loop guard holds one
                    // pending ref so a host response arriving mid-issue cannot
                    // re-queue this command before the whole batch is posted.
                    // Whoever drops the count to zero -- the guard release below
                    // when nothing is in flight, otherwise the final host
                    // completion -- re-enters Run() exactly once to reach `end:`.
                    // The guard guarantees the DMA fence is always completed,
                    // including the case where every blob is already in the
                    // requested state and no host command is issued at all.
                    AddPending();
                    for (size_t i = 0; i < num_maps; i++) {
                        VioGpuAllocation *allocation = m_allocations[map_idx[i]];
                        UINT ctxId = m_pDevice->m_Context.GetId();
                        AddPending();
                        BOOLEAN issued = isMap
                            ? allocation->MapBlob(ctxId, VioGpuCommand::QueueRunningCb, this)
                            : allocation->UnmapBlob(ctxId, VioGpuCommand::QueueRunningCb, this);
                        DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s fence_id=%d %s blob res_id=%d issued=%d\n", __FUNCTION__, m_FenceId, isMap ? "map" : "unmap", allocation->GetId(), issued));
                        if (!issued)
                        {
                            // Already in the requested state: no host round-trip
                            // and therefore no callback -- undo the tentative ref.
                            DropPending();
                        }
                    }
                    if (DropPending() == 0)
                    {
                        // Nothing was actually issued to the host (all blobs
                        // already in the requested state). No callback will
                        // re-queue us, so fall through to complete the fence.
                        break;
                    }
                    // At least one host map/unmap is in flight; the completion
                    // that drops the count to zero re-queues us to reach `end:`.
                    return;
                }

            case VIOGPU_CMD_BLT_CPU_COPY:
                {
                    // Blt present copy (see GenerateBltPresent).  The source and
                    // destination are the packet's own present allocations, which
                    // dxgkrnl keeps alive while the packet is pending.
                    VIOGPU_BLT_CPU_COPY_CMD body;
                    if (!m_KmdAuthored || cmdHdr->size < FIELD_OFFSET(VIOGPU_BLT_CPU_COPY_CMD, rects) ||
                        cmdHdr->size > sizeof(body))
                    {
                        DbgPrint(TRACE_LEVEL_ERROR, ("%s fence_id=%d invalid BLT_CPU_COPY (kmd=%d size=%u)\n",
                                                     __FUNCTION__, m_FenceId, m_KmdAuthored, cmdHdr->size));
                        break;
                    }
                    RtlZeroMemory(&body, sizeof(body));
                    RtlCopyMemory(&body, cmdBody, cmdHdr->size);
                    body.count = min(body.count, (UINT)((cmdHdr->size - FIELD_OFFSET(VIOGPU_BLT_CPU_COPY_CMD, rects)) /
                                                        sizeof(RECT)));
                    VioGpuAllocation *src =
                        m_allocationsLength > DXGK_PRESENT_SOURCE_INDEX ? m_allocations[DXGK_PRESENT_SOURCE_INDEX] : NULL;
                    VioGpuAllocation *dst = m_allocationsLength > DXGK_PRESENT_DESTINATION_INDEX
                                                ? m_allocations[DXGK_PRESENT_DESTINATION_INDEX]
                                                : NULL;
                    if (src == NULL || dst == NULL || (m_BarBltSource && !m_BarWriteReady))
                    {
                        break;
                    }
                    auto *timing = m_BltTiming.BuildQpc ? &m_BltTiming : NULL;
                    m_pAdapter->CopyBlt(src, dst, m_BltShadow, body, timing, m_BarBltSource == src);
                    break;
                }

            case VIOGPU_CMD_NOP:
            default:
                {
                    // DO NOTHING
                    break;
                }
        }
    }

end:
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s finished fence_id=%d, this=%p, m_pAdapter=%p\n", __FUNCTION__, m_FenceId, this, m_pAdapter));

    delete[] m_allocations;

    // Retire the DXGK fence. For a command with outstanding async submissions
    // (the render hot path) this already fired from the response DPC via
    // QueueRunningCb -> NotifyCompletion() -- the reliable delivery path -- and
    // is a guarded no-op here. Commands that finish synchronously in Run()
    // (NullRendering, empty bodies) have no DPC callback and retire here.
    NotifyCompletion();

    m_pCommander->CommandFinished(this);

    delete this;
}

PAGED_CODE_SEG_END

void VioGpuCommand::Discard()
{
    PAGED_CODE();

    // A monitored-fence signal must NOT be written here -- the packets queued
    // ahead of it were handed back too and have not executed -- it rides
    // along to the resubmission instead.
    if (m_Cookie != 0)
    {
        DbgPrint(TRACE_LEVEL_ERROR,
                 ("<---> %s fence_id=%d re-owned by dxgkrnl at preempt ack; parked for resubmission\n",
                  __FUNCTION__, m_FenceId));
        m_pCommander->Restamp(this);
        return;
    }

    // Unstamped: whatever the resubmission needs it rebuilds from the
    // packet's private data.
    DbgPrint(TRACE_LEVEL_ERROR,
             ("<---> %s fence_id=%d re-owned by dxgkrnl at preempt ack; fence-only, freed\n",
              __FUNCTION__, m_FenceId));
    FreeUnrun();
}

void VioGpuCommand::FreeUnrun()
{
    PAGED_CODE();

    if (m_MFenceKva != NULL)
    {
        m_pAdapter->MFenceMapUnpin(m_MFencePhys);
        m_MFenceKva = NULL;
    }
    delete[] m_allocations;
    m_allocations = NULL;
    delete this;
}

PAGED_CODE_SEG_BEGIN

template <typename T> NTSTATUS VioGpuCommand::AttachAllocations(T *allocations, UINT allocationListLength)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    m_allocations = new (NonPagedPoolNx) VioGpuAllocation *[allocationListLength];
    if (!m_allocations)
    {
        m_allocationsLength = 0;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    m_allocationsLength = allocationListLength;
    for (UINT i = 0; i < allocationListLength; i++)
    {
        VioGpuDeviceAllocation *deviceAllocation =
            VioGpuDeviceAllocation::FromHandle(allocations[i].hDeviceSpecificAllocation);
        if (deviceAllocation)
        {
            m_allocations[i] = deviceAllocation->GetAllocation();
        }
        else
        {
            m_allocations[i] = NULL;
        }
    }
    return STATUS_SUCCESS;
}

template NTSTATUS VioGpuCommand::AttachAllocations(DXGK_ALLOCATIONLIST *, UINT);
template NTSTATUS VioGpuCommand::AttachAllocations(DXGK_PRESENTALLOCATIONINFO *, UINT);

PAGED_CODE_SEG_END

#pragma code_seg(push)
#pragma code_seg()

void VioGpuCommand::QueueRunning()
{
    m_pCommander->QueueRunning(this);
}

void VioGpuCommand::NotifyCompletion()
{
    // Fire the DMA_COMPLETED interrupt at most once (both the DPC completion
    // path and the worker Run() epilogue can reach here).
    if (InterlockedExchange(&m_notified, 1) != 0)
    {
        return;
    }

    if (!NT_SUCCESS(m_RingFenceStatus))
    {
        m_pAdapter->ReportDmaFault(m_FenceId, m_NodeOrdinal, m_EngineOrdinal, m_RingFenceStatus);
        return;
    }

    // The reported fence must only ever ADVANCE.  dxgkrnl can preempt and
    // RESUBMIT a DMA buffer: the resubmission builds a fresh fence-only
    // command (consume-once) with a NEWER id that completes instantly, while
    // the preempted original still has async host ops in flight -- when those
    // finish, this path would report the OLDER id after the newer one.  dxgmms2
    // treats a regressing DMA_COMPLETED as fatal (bugcheck 0x119 arg1=1), and
    // without verifier the mis-ordered completion corrupts packet lifetime
    // under load.  A skipped report is semantically covered by the newer id,
    // since DMA_COMPLETED acknowledges everything <= N.
    //
    // ReportDmaCompleted runs the watermark check/advance and the interrupt
    // raise atomically under the interrupt lock, which is what makes them
    // mutually exclusive with the preempt ack.
    if (m_BltTiming.CopyEndQpc)
        m_BltTiming.CompleteQpc = KeQueryPerformanceCounter(NULL).QuadPart;
    if (!m_pAdapter->ReportDmaCompleted(m_FenceId, m_NodeOrdinal, m_EngineOrdinal))
    {
        DbgPrint(TRACE_LEVEL_WARNING,
                 ("<---> %s SKIP fence_id=%d (duplicate/regressing or preempt-acked)\n",
                  __FUNCTION__, m_FenceId));
    }
    else
    {
        if (m_BltTiming.CompleteQpc)
        {
            m_BltTiming.Node = m_NodeOrdinal;
            m_BltTiming.Fence = m_FenceId;
            m_pAdapter->RecordBltTiming(m_BltTiming);
        }
        if (m_CddPresent.Kind)
        {
            m_CddPresent.Kind = VIOGPU_CDD_ROUTE_COMPLETE;
            m_CddPresent.PresentQpc = m_CddPresent.Qpc;
            m_CddPresent.Index = m_FenceId;
            m_pAdapter->RecordCddRoute(m_CddPresent);
        }
    }
}

void VioGpuCommand::QueueRingFenceCb(void *cmd, void *request, void *response)
{
    auto *self = static_cast<VioGpuCommand *>(cmd);
    const auto *submitted = static_cast<const GPU_CTRL_HDR *>(request);
    const auto *reply = static_cast<const GPU_CTRL_HDR *>(response);
    if (submitted && reply && reply->type == VIRTIO_GPU_RESP_OK_NODATA &&
        (reply->flags & VIRTIO_GPU_FLAG_FENCE) && reply->fence_id == submitted->fence_id)
    {
        self->m_pAdapter->NoteDirectFenceMarker(self->m_NodeOrdinal);
    }
    else
    {
        self->m_RingFenceStatus = STATUS_IO_DEVICE_ERROR;
    }
    QueueRunningCb(cmd, request, response);
}

void VioGpuCommand::BarWriteCb(void *command, void *ready, void *)
{
    auto *self = static_cast<VioGpuCommand *>(command);
    self->m_BarWriteReady = ready != NULL;
    QueueRunningCb(command, NULL, NULL);
}

void VioGpuCommand::QueueRunningCb(void *cmd, void *, void *)
{
    VioGpuCommand *self = (VioGpuCommand *)cmd;
    // Pair with the AddPending() that ran before the matching submit.
    // Re-queue only when this was the LAST outstanding submission: a
    // single DMA body can issue several async ops (e.g. a multi-index
    // MAP_BLOB), and Run() must re-enter exactly once -- when they have
    // all completed -- to advance past the command and reach `end:`.
    // Dropping to zero is the unique edge that re-queues; an earlier
    // completion just decrements. Drop before queue so the dtor's
    // zero-pending assertion can't observe a transient count.
    if (self->DropPending() == 0)
    {
        // This callback runs inside VioGpuAdapter::DpcRoutine's response drain.
        // If the whole DMA buffer is now drained (Run advanced m_pCommand past
        // the last command before the matching submit returned), the DXGK
        // command is complete: retire its fence HERE, in the DPC, so the
        // DMA_COMPLETED interrupt is committed by the SAME DpcRoutine pass's
        // DxgkCbNotifyDpc. Firing it from the commander worker thread instead
        // defers it into an async NotifyInterrupt whose queued notification can
        // be dropped by dxgkrnl's interrupt buffer under sustained render load,
        // losing the last fence of a workload so the scheduler TDRs an idle
        // engine (submitted==completed). The worker still re-enters Run() to do
        // the paged cleanup (delete); its NotifyCompletion() is a
        // guarded no-op.
        if (self->m_pCommand >= self->m_pEnd)
        {
            self->NotifyCompletion();
        }
        self->QueueRunning();
    }
}

#pragma code_seg(pop)

PAGED_CODE_SEG_BEGIN

VioGpuCommander::VioGpuCommander(VioGpuAdapter *pAdapter)
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    m_pAdapter = pAdapter;
    m_bStopWorkThread = FALSE;
    m_pWorkThread = NULL;

    KeInitializeEvent(&m_QueueEvent, SynchronizationEvent, FALSE);

    InitializeListHead(&m_SubmittedQueue);
    InitializeListHead(&m_RunningQueue);
    KeInitializeSpinLock(&m_Lock);

    m_running = 0;
    m_parked = 0;
    KeInitializeSpinLock(&m_StampLock);
    InitializeListHead(&m_StampList);
    m_StampCounter = 0;
    m_StampSecret = 0;
    RtlZeroMemory(m_NodeQueue, sizeof(m_NodeQueue));
}

NTSTATUS VioGpuCommander::Start()
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    HANDLE threadHandle = 0;

    LARGE_INTEGER pc = KeQueryPerformanceCounter(NULL);
    ULONG seed = pc.LowPart ^ (ULONG)(ULONG_PTR)this;
    m_StampSecret = ((ULONGLONG)RtlRandomEx(&seed) << 32) | RtlRandomEx(&seed);

    NTSTATUS status = PsCreateSystemThread(&threadHandle,
                                           (ACCESS_MASK)0,
                                           NULL,
                                           (HANDLE)0,
                                           NULL,
                                           VioGpuCommander::ThreadWork,
                                           this);

    if (!NT_SUCCESS(status))
    {
        DbgPrint(TRACE_LEVEL_FATAL, ("%s failed to create command worker thread, status %x\n", __FUNCTION__, status));
        VioGpuDbgBreak();
        return status;
    }

    // Without the ETHREAD reference Stop() has nothing to wait on, so treat a
    // reference failure the way HWInit does: tell the worker to exit and fail
    // the start rather than leave an orphan running against a torn-down adapter.
    status = ObReferenceObjectByHandle(threadHandle,
                                       THREAD_ALL_ACCESS,
                                       NULL,
                                       KernelMode,
                                       (PVOID *)(&m_pWorkThread),
                                       NULL);

    ZwClose(threadHandle);

    if (!NT_SUCCESS(status))
    {
        DbgPrint(TRACE_LEVEL_FATAL,
                 ("%s ObReferenceObjectByHandle failed status=0x%x; signalling worker to exit\n",
                  __FUNCTION__,
                  status));
        m_pWorkThread = NULL;
        InterlockedExchange(&m_bStopWorkThread, TRUE);
        KeSetEvent(&m_QueueEvent, IO_NO_INCREMENT, FALSE);
        VioGpuDbgBreak();
        return status;
    }

    return status;
}

void VioGpuCommander::Stop()
{
    PAGED_CODE();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    LARGE_INTEGER timeout = {0};
    // The opt-in path drains parked consumers on the worker. Their expiry
    // DPC runs until the adapter is destroyed.
    timeout.QuadPart = Int32x32To64(g_VioGpuParkTerminalWaits ? 3000 : 1000, -10000);

    InterlockedExchange(&m_bStopWorkThread, TRUE);
    KeSetEvent(&m_QueueEvent, IO_NO_INCREMENT, FALSE);

    // Idempotent: Stop runs both from the StartDevice error path and from
    // DxgkDdiStopDevice, and the thread only exists after a successful Start.
    if (m_pWorkThread == NULL)
    {
        return;
    }

    if (KeWaitForSingleObject(m_pWorkThread, Executive, KernelMode, FALSE, &timeout) == STATUS_TIMEOUT)
    {
        DbgPrint(TRACE_LEVEL_FATAL, ("---> Failed to exit the worker thread; leaking it to avoid a UAF\n"));
        VioGpuDbgBreak();
        return;
    }

    ObDereferenceObject(m_pWorkThread);
    m_pWorkThread = NULL;

    FreeStamped(NULL);
}

void VioGpuCommander::ThreadWork(PVOID Context)
{
    PAGED_CODE();

    VioGpuCommander *pdev = reinterpret_cast<VioGpuCommander *>(Context);
    pdev->ThreadWorkRoutine();
}

PAGED_CODE_SEG_END

#pragma code_seg(push)
#pragma code_seg()

bool VioGpuCommander::FitsFenceWindow(const VioGpuCommand *command) const
{
    const UINT node = command->m_NodeOrdinal;
    const UINT completed = (UINT)InterlockedCompareExchange(&m_pAdapter->m_FenceNodes[node].LastCompletedFenceId, 0, 0);
    return command->m_FenceId - completed <= VioGpuAdapter::VIOGPU_FENCE_WINDOW;
}

bool VioGpuCommander::IsContextGateProbeKick(const VioGpuCommand *command) const
{
    if (command->m_pCommand == command->m_pEnd ||
        (size_t)(command->m_pEnd - command->m_pCommand) < sizeof(VIOGPU_COMMAND_HDR))
        return false;
    const auto *header = reinterpret_cast<const VIOGPU_COMMAND_HDR *>(command->m_pCommand);
    return header->type == VIOGPU_CMD_SUBMIT && (header->flags & VIOGPU_EXECBUF_GATE_PROBE);
}

bool VioGpuCommander::IsVenusTransport(const VioGpuCommand *command) const
{
    // Fence-only packets retire through the node watermark. A Venus
    // transport submission can carry the decoder wake that a marker needs.
    if (command->m_pCommand == command->m_pEnd)
        return true;
    if (!command->m_pDevice || command->m_pDevice->m_Context.GetCapset() != VIRTIO_GPU_CAPSET_VENUS ||
        (size_t)(command->m_pEnd - command->m_pCommand) < sizeof(VIOGPU_COMMAND_HDR))
        return false;

    const auto *header = reinterpret_cast<const VIOGPU_COMMAND_HDR *>(command->m_pCommand);
    return header->size == (size_t)(command->m_pEnd - command->m_pCommand) - sizeof(*header) &&
           (header->type == VIOGPU_CMD_RING_FENCE ||
            (header->type == VIOGPU_CMD_SUBMIT && !(header->flags & VIOGPU_EXECBUF_VIRGL)));
}

/* Must stay resident even though it is entered at PASSIVE_LEVEL: the
 * dequeue loop executes between LockQueue and UnlockQueue, i.e. at
 * DISPATCH_LEVEL, where an instruction fetch from a paged-out page is
 * bugcheck 0xD1 (EXECUTE) rather than a fault the system can service. */
void VioGpuCommander::ThreadWorkRoutine(void)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("<---> %s\n", __FUNCTION__));

    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);

    for (;;)
    {
        KeWaitForSingleObject(&m_QueueEvent, Executive, KernelMode, FALSE, NULL);

        if (m_bStopWorkThread && !m_parked)
        {
            PsTerminateSystemThread(STATUS_SUCCESS);
            break;
        }

        while (!m_bStopWorkThread && m_running < VIOGPU_MAX_RUNNING)
        {
            VioGpuCommand *command = NULL;
            BOOLEAN drop = FALSE;
            KIRQL oldIrql;
            LockQueue(&oldIrql);
            ULONG blockedNodes = 0;
            for (auto *entry = m_SubmittedQueue.Flink; entry != &m_SubmittedQueue; entry = entry->Flink)
            {
                auto *pending = CONTAINING_RECORD(entry, VioGpuCommand, list_entry);
                const UINT node = pending->NodeOrdinal();
                const ULONG nodeBit = 1u << node;
                auto &state = m_NodeQueue[node];
                if ((blockedNodes & nodeBit) || state.PreemptHold || state.Parked)
                    continue;

                drop = state.DropActive && (LONG)(pending->FenceId() - state.DropThroughFenceId) <= 0;
                if (!drop && state.ParkedContextGate &&
                    pending->m_pDevice == state.ParkedContextGate->m_pDevice)
                {
                    m_pAdapter->NoteContextGateDispatch(true);
                    continue;
                }
                if (!drop && (state.ParkedRingFences || state.ParkedContextGate))
                {
                    // Empty packets do no work ahead of the watermark.
                    // An MFence stamp still defers its write to that watermark.
                    const bool fits = FitsFenceWindow(pending);
                    const bool admitted = fits && IsVenusTransport(pending);
                    if (state.ParkedRingFences)
                        m_pAdapter->NoteMarkerAdmission(admitted);
                    if (!admitted)
                    {
                        if (state.ParkedContextGate)
                            m_pAdapter->NoteContextGateReject(fits);
                        blockedNodes |= nodeBit;
                        continue;
                    }
                    if (state.ParkedContextGate && pending->m_pCommand != pending->m_pEnd)
                        m_pAdapter->NoteContextGateDispatch(false);
                }
                RemoveEntryList(entry);
                command = pending;
                if (!drop)
                {
                    if (g_VioGpuSameNodeGateBypass && IsContextGateProbeKick(command))
                        m_pAdapter->NoteContextGateProbe(true);
                    // Every id dxgkrnl re-owned is behind this one now.
                    state.DropActive = FALSE;
                    // A skipped context can resume behind the latest dispatch.
                    if (!g_VioGpuSameNodeGateBypass || !state.LastDequeuedFenceId ||
                        (LONG)(command->FenceId() - state.LastDequeuedFenceId) > 0)
                    {
                        state.LastDequeuedFenceId = command->FenceId();
                    }
                }
                break;
            }
            UnlockQueue(oldIrql);
            if (command == NULL)
            {
                break;
            }
            if (drop)
            {
                command->Discard();
                continue;
            }
            QueueRunning(command);
            m_running++;
        }

        DbgPrint(TRACE_LEVEL_VERBOSE, ("%s Running command\n", __FUNCTION__));
        while (true)
        {
            VioGpuCommand *command = DequeueRunning(m_bStopWorkThread != FALSE);
            if (command == NULL)
            {
                break;
            }
            command->Run();
        }
    }
}

#pragma code_seg(pop)

PAGED_CODE_SEG_BEGIN

void VioGpuCommander::ParkTerminalWait(VioGpuCommand *command, ParkedWait kind)
{
    PAGED_CODE();
    if (command->m_pendingCallbacks != 1 ||
        (kind != ParkedWait::BarWrite && (!g_VioGpuParkTerminalWaits || command->m_pCommand != command->m_pEnd)))
    {
        return;
    }

    // Ring markers observe the host queue. Its transport must stay runnable
    // while WDDM retirement waits for the marker's fence.
    auto &node = m_NodeQueue[command->NodeOrdinal()];
    ASSERT(!node.Parked && m_running);
    if (kind == ParkedWait::RingFence)
        ++node.ParkedRingFences;
    else if (kind == ParkedWait::ContextGate && g_VioGpuSameNodeGateBypass && command->m_pDevice &&
             command->m_pDevice->m_Context.GetCapset() == VIRTIO_GPU_CAPSET_VENUS)
    {
        ASSERT(!node.ParkedContextGate);
        node.ParkedContextGate = command;
        m_pAdapter->NoteContextGateParked();
    }
    else
        node.Parked = TRUE;
    command->m_ParkedRingFence = kind == ParkedWait::RingFence;
    command->m_ParkedForCompletion = TRUE;
    ++m_parked;
    --m_running;
    KeSetEvent(&m_QueueEvent, IO_NO_INCREMENT, FALSE);
}

void VioGpuCommander::CommandFinished(VioGpuCommand *command)
{
    PAGED_CODE();
    if (command->m_ParkedForCompletion)
    {
        ASSERT(m_parked);
        auto &node = m_NodeQueue[command->NodeOrdinal()];
        if (command->m_ParkedRingFence)
        {
            ASSERT(node.ParkedRingFences);
            --node.ParkedRingFences;
        }
        else if (node.ParkedContextGate == command)
            node.ParkedContextGate = NULL;
        else
            node.Parked = FALSE;
        --m_parked;
    }
    else
    {
        ASSERT(m_running);
        --m_running;
    }
    KeSetEvent(&m_QueueEvent, IO_NO_INCREMENT, FALSE);
}

PAGED_CODE_SEG_END

#pragma code_seg(push)
#pragma code_seg()

/* Both entered at DISPATCH_LEVEL, so neither may be pageable:
 * PreemptHold from DxgkDdiPreemptCommand (documented DISPATCH_LEVEL),
 * PreemptRelease from ReportDmaCompleted inside the response DPC. */
void VioGpuCommander::PreemptHold(UINT node, UINT *lastDequeued)
{
    KIRQL oldIrql;
    LockQueue(&oldIrql);
    m_NodeQueue[node].PreemptHold = TRUE;
    *lastDequeued = m_NodeQueue[node].LastDequeuedFenceId;
    UnlockQueue(oldIrql);
}

void VioGpuCommander::PreemptRelease(UINT node, UINT dropThrough)
{
    KIRQL oldIrql;
    LockQueue(&oldIrql);
    auto &state = m_NodeQueue[node];
    state.PreemptHold = FALSE;
    // 0 is never a submission id: it means "resume, drop nothing".
    state.DropActive = dropThrough != 0;
    state.DropThroughFenceId = dropThrough;
    UnlockQueue(oldIrql);
    KeSetEvent(&m_QueueEvent, IO_NO_INCREMENT, FALSE);
}

#pragma code_seg(pop)

PAGED_CODE_SEG_BEGIN

NTSTATUS VioGpuCommander::Patch(const DXGKARG_PATCH *pPatch)
{
    PAGED_CODE();

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--> %s \n", __FUNCTION__));

    VioGpuDevice *pDevice = VioGpuDevice::FromHandle(pPatch->hContext);

    for (UINT i = 0; i < pPatch->AllocationListSize; i++)
    {
        const DXGK_ALLOCATIONLIST *allocList = &pPatch->pAllocationList[i];
        VioGpuDeviceAllocation *deviceAllocation = VioGpuDeviceAllocation::FromHandle(allocList->hDeviceSpecificAllocation);
        VioGpuAllocation *allocation = deviceAllocation ? deviceAllocation->GetAllocation() : nullptr;
        if (allocation)
        {
            allocation->m_SegmentAddress = allocList->PhysicalAddress;
        }
        if (allocation && allocation->IsBlob())
        {
            // The KMD-owned shmem placement (EscapeResourceInfo) is the
            // single authority for a mappable blob's window offset: the
            // guest user mapping AND the host MAP_BLOB both derive from
            // it.  VidMm's allocation lists (paging buffers under WDDM2)
            // carry VidMm's OWN segment placement, assigned independently
            // of ShmemAlloc; letting it overwrite MapOffset makes the host
            // map diverge from the guest window and stacks different blobs
            // on one BAR offset, so each guest window aliases foreign
            // memory.
            //
            // The test is the allocation CLASS, not IsKmdShmemPlaced():
            // Patch does not take the allocation lock the escape holds, so
            // testing the latch would still let a Patch that read it as
            // clear overwrite the offset the escape is publishing.  Every
            // blob the escape places is mappable, so declining the whole
            // class leaves no writer to race.
            if (allocation->IsMappable())
            {
                ULONGLONG vidmmOff = allocList->PhysicalAddress.QuadPart - VioGpuAdapter::SHMEM_GPU_BASE_VA;
                if (vidmmOff != allocation->m_Blob.MapOffset)
                {
                    DbgPrint(TRACE_LEVEL_VERBOSE,
                             ("<--> %s res_id=%d KEEPING kmd-owned off=0x%llx (VidMm wanted 0x%llx)\n",
                              __FUNCTION__,
                              allocation->GetId(),
                              allocation->m_Blob.MapOffset,
                              vidmmOff));
                }
            }
            else
            {
                allocation->m_Blob.MapOffset = allocList->PhysicalAddress.QuadPart -
                                               VioGpuAdapter::SHMEM_GPU_BASE_VA;
            }
            DbgPrint(TRACE_LEVEL_VERBOSE, ("<--> %s res_id=%d base=%p addr=%p off=%llx\n",
                                           __FUNCTION__,
                                           allocation->GetId(),
                                           pDevice->m_pAdapter->GetShmemPA(),
                                           allocList->PhysicalAddress.QuadPart,
                                           allocation->m_Blob.MapOffset));
        }
    }

    return STATUS_SUCCESS;
}

PAGED_CODE_SEG_END

#pragma code_seg(push)
#pragma code_seg()
NTSTATUS VioGpuCommander::SubmitCommand(const DXGKARG_SUBMITCOMMAND *pSubmitCommand)
{
    VIOGPU_ASSERT(pSubmitCommand != NULL);

    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s fence_id=%d\n", __FUNCTION__, pSubmitCommand->SubmissionFenceId));

    // Consume-once lives in the stamp table: Take removes the command, so a
    // resubmission of the same buffer (or a recycled buffer's stale cookie)
    // finds nothing and builds a fresh fence-only command.  Resurrecting a
    // command twice would double-insert it into the submit queue (0x139).
    VioGpuCommand *cmd = NULL;
    if (pSubmitCommand->pDmaBufferPrivateData && pSubmitCommand->DmaBufferPrivateDataSize >= sizeof(ULONGLONG))
    {
        cmd = Take(*(const ULONGLONG *)pSubmitCommand->pDmaBufferPrivateData,
                   VioGpuDevice::FromHandle(pSubmitCommand->hContext));
        // Release the build-phase hold that kept this slot from being
        // cleared by later operations batched into the same paging buffer.
        InterlockedCompareExchangePointer(&m_pAdapter->m_PagingStampPriv,
                                          NULL,
                                          pSubmitCommand->pDmaBufferPrivateData);
    }

    if (!cmd)
    {
        cmd = new (NonPagedPoolNx) VioGpuCommand(m_pAdapter);
    }

    if (!cmd)
    {
        DbgPrint(TRACE_LEVEL_ERROR,
                 ("%s failed to allocate command; completing fence_id=%d without work\n",
                  __FUNCTION__,
                  pSubmitCommand->SubmissionFenceId));
        m_pAdapter->CompleteFenceWithoutWork(pSubmitCommand->SubmissionFenceId,
                                             pSubmitCommand->NodeOrdinal,
                                             pSubmitCommand->EngineOrdinal);
        return STATUS_SUCCESS;
    }

    cmd->PrepareSubmit(pSubmitCommand);
    InterlockedExchange(&m_pAdapter->m_FenceNodes[pSubmitCommand->NodeOrdinal].LastSubmittedFenceId,
                        pSubmitCommand->SubmissionFenceId);
    QueueSubmitted(cmd);

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s\n", __FUNCTION__));
    return STATUS_SUCCESS;
}

NTSTATUS VioGpuCommander::SubmitCommandVirtual(const DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand)
{
    VIOGPU_ASSERT(pSubmitCommand != NULL);

    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s fence_id=%d\n", __FUNCTION__, pSubmitCommand->SubmissionFenceId));

    // Only a cookie in our layout is looked up: dxgkrnl paging packets reach
    // this DDI too with private data that is not ours.  User mode writes the
    // whole block on virtual contexts, so the cookie must also be one the
    // stamp table holds for this context.
    VioGpuCommand *cmd = NULL;
    bool ringFence = false;
    if (pSubmitCommand->pDmaBufferPrivateData &&
        pSubmitCommand->DmaBufferPrivateDataSize >= sizeof(VIOGPU_DMA_PRIVATE))
    {
        const VIOGPU_DMA_PRIVATE *priv = (const VIOGPU_DMA_PRIVATE *)pSubmitCommand->pDmaBufferPrivateData;
        if (priv->magic == VIOGPU_DMA_PRIV_MAGIC)
        {
            if (priv->bodySize >= sizeof(VIOGPU_COMMAND_HDR))
            {
                const auto *header = reinterpret_cast<const VIOGPU_COMMAND_HDR *>(priv->body);
                ringFence = header->type == VIOGPU_CMD_RING_FENCE;
            }
            cmd = Take(priv->cmdRaw, VioGpuDevice::FromHandle(pSubmitCommand->hContext));
            // See SubmitCommand: release the build-phase hold on this slot.
            InterlockedCompareExchangePointer(&m_pAdapter->m_PagingStampPriv,
                                              NULL,
                                              pSubmitCommand->pDmaBufferPrivateData);
        }
    }

    if (!cmd)
    {
        cmd = new (NonPagedPoolNx) VioGpuCommand(m_pAdapter);
        if (!cmd)
        {
            if (ringFence)
            {
                m_pAdapter->ReportDmaFault(pSubmitCommand->SubmissionFenceId, pSubmitCommand->NodeOrdinal,
                                           pSubmitCommand->EngineOrdinal, STATUS_INSUFFICIENT_RESOURCES);
                return STATUS_SUCCESS;
            }
            DbgPrint(TRACE_LEVEL_ERROR,
                     ("%s failed to allocate command; completing fence_id=%d without work\n",
                      __FUNCTION__,
                      pSubmitCommand->SubmissionFenceId));
            m_pAdapter->CompleteFenceWithoutWork(pSubmitCommand->SubmissionFenceId,
                                                 pSubmitCommand->NodeOrdinal,
                                                 pSubmitCommand->EngineOrdinal);
            return STATUS_SUCCESS;
        }
    }

    cmd->PrepareSubmitVirtual(pSubmitCommand);
    if (g_VioGpuSameNodeGateBypass && IsContextGateProbeKick(cmd))
        m_pAdapter->NoteContextGateProbe(false);
    InterlockedExchange(&m_pAdapter->m_FenceNodes[pSubmitCommand->NodeOrdinal].LastSubmittedFenceId,
                        pSubmitCommand->SubmissionFenceId);
    QueueSubmitted(cmd);

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s\n", __FUNCTION__));
    return STATUS_SUCCESS;
}

ULONGLONG VioGpuCommander::Stamp(VioGpuCommand *cmd, VioGpuDevice *pDevice)
{
    const ULONGLONG n = (ULONGLONG)InterlockedIncrement64(&m_StampCounter);
    // The counter keeps cookies unique; the keyed low half makes them
    // unguessable.  Never 0, which means "no command".
    ULONGLONG cookie = (n << 32) | (ULONG)(((n * 0x9E3779B97F4A7C15ull) ^ m_StampSecret) >> 16);
    if (cookie == 0)
    {
        cookie = 1;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StampLock, &oldIrql);
    cmd->m_Cookie = cookie;
    cmd->m_pStampDevice = pDevice;
    cmd->m_Stamped = TRUE;
    InsertTailList(&m_StampList, &cmd->m_StampEntry);
    KeReleaseSpinLock(&m_StampLock, oldIrql);
    return cookie;
}

void VioGpuCommander::StampInto(VioGpuCommand *cmd, VioGpuDevice *pDevice, void *priv, ULONG privSize)
{
    if (priv != NULL && privSize >= sizeof(ULONGLONG))
    {
        *(ULONGLONG *)priv = Stamp(cmd, pDevice);
    }
}

void VioGpuCommander::Restamp(VioGpuCommand *cmd)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StampLock, &oldIrql);
    if (!cmd->m_Stamped)
    {
        cmd->m_Stamped = TRUE;
        InsertTailList(&m_StampList, &cmd->m_StampEntry);
    }
    KeReleaseSpinLock(&m_StampLock, oldIrql);
}

void VioGpuCommander::Unstamp(VioGpuCommand *cmd)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StampLock, &oldIrql);
    if (cmd->m_Stamped)
    {
        RemoveEntryList(&cmd->m_StampEntry);
        cmd->m_Stamped = FALSE;
    }
    KeReleaseSpinLock(&m_StampLock, oldIrql);
}

VioGpuCommand *VioGpuCommander::Take(ULONGLONG cookie, VioGpuDevice *pDevice)
{
    if (cookie == 0)
    {
        return NULL;
    }
    VioGpuCommand *found = NULL;
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StampLock, &oldIrql);
    for (LIST_ENTRY *e = m_StampList.Flink; e != &m_StampList; e = e->Flink)
    {
        VioGpuCommand *cmd = CONTAINING_RECORD(e, VioGpuCommand, m_StampEntry);
        if (cmd->m_Cookie != cookie)
        {
            continue;
        }
        if (cmd->m_pStampDevice == NULL || cmd->m_pStampDevice == pDevice)
        {
            RemoveEntryList(&cmd->m_StampEntry);
            cmd->m_Stamped = FALSE;
            found = cmd;
        }
        break;
    }
    KeReleaseSpinLock(&m_StampLock, oldIrql);
    return found;
}

void VioGpuCommander::FreeStamped(VioGpuDevice *pDevice)
{
    PAGED_CODE();

    for (;;)
    {
        VioGpuCommand *cmd = NULL;
        KIRQL oldIrql;
        KeAcquireSpinLock(&m_StampLock, &oldIrql);
        for (LIST_ENTRY *e = m_StampList.Flink; e != &m_StampList; e = e->Flink)
        {
            VioGpuCommand *c = CONTAINING_RECORD(e, VioGpuCommand, m_StampEntry);
            if (pDevice == NULL || c->m_pStampDevice == pDevice)
            {
                RemoveEntryList(e);
                c->m_Stamped = FALSE;
                cmd = c;
                break;
            }
        }
        KeReleaseSpinLock(&m_StampLock, oldIrql);
        if (cmd == NULL)
        {
            break;
        }
        cmd->FreeUnrun();
    }
}

_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_saves_global_(OldIrql,
                                                        Irql) _IRQL_raises_(DISPATCH_LEVEL) void VioGpuCommander::
                                                                                                    LockQueue(KIRQL *Irql)
{
    KIRQL SavedIrql = KeGetCurrentIrql();
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s at IRQL %d\n", __FUNCTION__, SavedIrql));

    if (SavedIrql < DISPATCH_LEVEL)
    {
        KeAcquireSpinLock(&m_Lock, &SavedIrql);
    }
    else if (SavedIrql == DISPATCH_LEVEL)
    {
        KeAcquireSpinLockAtDpcLevel(&m_Lock);
    }
    else
    {
        VioGpuDbgBreak();
    }
    *Irql = SavedIrql;

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s\n", __FUNCTION__));
}

_IRQL_requires_(DISPATCH_LEVEL) _IRQL_restores_global_(OldIrql, Irql) void VioGpuCommander::UnlockQueue(KIRQL Irql)
{
    DbgPrint(TRACE_LEVEL_VERBOSE, ("---> %s at IRQL %d\n", __FUNCTION__, Irql));

    if (Irql < DISPATCH_LEVEL)
    {
        KeReleaseSpinLock(&m_Lock, Irql);
    }
    else
    {
        KeReleaseSpinLockFromDpcLevel(&m_Lock);
    }

    DbgPrint(TRACE_LEVEL_VERBOSE, ("<--- %s\n", __FUNCTION__));
}

VioGpuCommand *VioGpuCommander::DequeueRunning(bool parkedOnly)
{
    KIRQL oldIrql;
    LockQueue(&oldIrql);
    VioGpuCommand *result = NULL;
    for (auto *entry = m_RunningQueue.Flink; entry != &m_RunningQueue; entry = entry->Flink)
    {
        auto *command = CONTAINING_RECORD(entry, VioGpuCommand, list_entry);
        if (!parkedOnly || command->m_ParkedForCompletion)
        {
            RemoveEntryList(entry);
            result = command;
            break;
        }
    }
    UnlockQueue(oldIrql);
    return result;
}

void VioGpuCommander::QueueRunning(VioGpuCommand *cmd)
{
    KIRQL oldIrql;
    LockQueue(&oldIrql);
    InsertTailList(&m_RunningQueue, &cmd->list_entry);
    UnlockQueue(oldIrql);

    KeSetEvent(&m_QueueEvent, IO_NO_INCREMENT, FALSE);
}

VioGpuCommand *VioGpuCommander::DequeueSubmitted()
{
    KIRQL oldIrql;
    LockQueue(&oldIrql);
    PLIST_ENTRY result = NULL;
    if (!IsListEmpty(&m_SubmittedQueue))
    {
        result = RemoveHeadList(&m_SubmittedQueue);
    }
    UnlockQueue(oldIrql);
    if (!result)
    {
        return NULL;
    }
    return CONTAINING_RECORD(result, VioGpuCommand, list_entry);
}

void VioGpuCommander::QueueSubmitted(VioGpuCommand *cmd)
{
    KIRQL oldIrql;
    LockQueue(&oldIrql);
    InsertTailList(&m_SubmittedQueue, &cmd->list_entry);
    UnlockQueue(oldIrql);

    KeSetEvent(&m_QueueEvent, IO_NO_INCREMENT, FALSE);
}

#pragma code_seg(pop)
