# Sync migration smoke baseline

Use the VM with the known .2308 driver. Copy this folder into Windows
and run `Run-SyncSmoke.cmd`. Keep the test windows visible. The runner
opens short D3D11 flip and blt, D3D12 flip, Vulkan FIFO and stock EVR WMV
checks in both architectures. The WMV check stops after sampling startup.
A normal run takes roughly a minute. Share the `vgpu-sync-smoke-*`
folder on the desktop.

Tearcheck samples the guest desktop. Low coverage is inconclusive,
and any mixed-frame capture is saved in the matching case folder.
The D3D12 test also checks the final queue fence. The timing lines
measure wall time for ExecuteCommandLists and Vulkan fence waits.
They include API overhead, scheduling, and any waiting already inside
the driver. The .2308 x86 and x64 adapter-restart results serve as the
restart baseline.

## Source review

- `VIOGPU_MAX_RUNNING` is 1. GATE, PRESENT_WAIT and the synchronous
  host-submit path return to the worker but keep that slot until
  `CommandFinished`. Nonzero-ring fire-and-forget submissions can
  have multiple host responses outstanding. This distinction matters
  when deciding what can park.
- The Windows drain fence is a WDDM completion fence. Venus's existing
  nonzero-ring submits pair a host fence with a Venus ring command.
  Verify that a guest marker orders actual queue work before replacing
  the drain. Test same-context ordering first and then two contexts.
  Record the wire fence median and tail latency in the same test.
- A guest-private marker can reuse virtio-gpu's context and ring fence
  header. The protocol guarantees completion order on the same
  context and ring, and a fence request needs a host command with the
  required completion semantics. Resolve the context from driver-owned
  state before allowing another D3D context to wait on it.
- Start the commander change by letting an eligible waiting packet
  release its execution slot. Keep ownership until completion and
  preserve submission order and contiguous WDDM retirements per node
  across asynchronous completions, preemption, reset and stop. The
  existing 256-entry completion window jumps the watermark on
  overflow. A parked head needs a per-node bound on fence distance
  so later completions cannot falsely retire it.
- Shared NT handles and per-surface DWM fences need separate checks.
  A sampled surface and its GPU copy or reader fence must stay alive
  through completion. The later CPU copy reduction also needs explicit
  lifetime for the readback pages and a release on drop or device loss.

The smoke baseline leaves the detailed drain wait, blt hold and copy
CPU time, and the cross-context host marker for the first focused
implementation and trace.
