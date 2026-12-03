# Synchronization migration Phase 1

Driver 1.0.26335.2411 enables the D3D12 relay by default on eligible direct queues. The accepted configuration uses virglrenderer 1.3.0 with the local Venus sync-file patch. The short D3D12 throughput, fence correctness, and active adapter restart checks passed on x64 and x86. Forced TDR and hardware preemption have not been exercised.

## Queue and present ordering

- Triton submits ordinary D3D12 work to vkd3d and arms a private marker on the corresponding Venus queue. The marker orders against the Venus command ring and earlier GPU work on that queue. The kernel completes the marker event on a matching successful host reply.
- Triton queues a wait on a WDDM monitored fence on the consumer context and returns to the runtime. A Windows threadpool callback advances the monitored fence when the marker event arrives. Each queue can hold eight outstanding markers. Publication stays monotonic even if callback execution order differs from host completion order.
- A command list containing a copy recorded by the blt present callback drains before returning to the runtime, at the shared-surface handoff. List reset clears that classification. CPU blt readback still waits for the data it will read. An unavailable relay or a full marker pool can use the synchronous drain.
- Set `VGPU_D3D12_SCHEDULER_WAIT=0` before launching an application to roll that process back to the synchronous path.

## Verification

| Run | Result |
| --- | --- |
| Venus queue-marker probes | A held producer kept its marker pending while a separate context completed. A WDDM context-local wait allowed unrelated work to progress. |
| .2410 same-session x64 and x86 smoke test | All six cases passed. The targeted present-copy drain reached 1,122 FPS x64 and 1,086 FPS x86, compared with 714 and 730 for the synchronous baseline and 555 and 628 for relaying all batches. The targeted mode relayed all 8,869 markers, with no relay fallbacks, timeouts, mixed frames, or back-buffer waits. |
| .2411 default-path PnP restart | The adapter returned to OK. Both old clients exited on device removal and each logged one failed relay setup during restart. The fresh clients relayed all 11,146 markers, completed their requested D3D12 fence values, and captured 163 frames without mixing. There were no fresh relay fallbacks, timeouts, or back-buffer waits. Fresh throughput was 1,408 FPS x64 and 1,367 FPS x86. |

The Windows evidence is in `vgpu-sync-smoke-20261203-205959-847` and `vgpu-scheduler-recovery-20261204-000705-427`. The packaged recovery runner clears the old relay overrides before starting both workloads, restarts the adapter once, and then verifies the default relay and targeted present drain on fresh devices.

## Differences from the original plan

- The kernel completes an event and user mode signals the monitored fence. Direct KMD publication of the monitored fence was deferred. An engine-wide KMD gate could block its own producer, so the shipping relay uses a WDDM context-local wait.
- The plan's removal of legacy gate and present-fence paths is still open. The present copy and CPU readback keep their completion boundaries. Moving the shared-surface wait to the consumer requires the later DWM synchronization work.
- Terminal deferred CPU blts and selected existing waits can park to let the other node run. Same-node bypass between contexts remains deferred. It requires admission bounds for the completion window and preemption accounting for work that starts ahead of an earlier queued fence.
- The host setup is a deliberate change from the original guest-only plan. The Linux render server sleeps in `poll()` on an exported Vulkan sync file. This avoids the 10 ms host blocking-wait behavior reproduced in the Venus workload. The native RTX 4090 probe did not reproduce that delay outside the VM workload.
- PnP restart satisfies the tested recovery case. Forced TDR and hardware preemption remain open, and the short checks do not establish long-session behavior.
