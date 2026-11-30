# PS3 TO PS5 LLVM RPCS3 RECOMPILER v0.5

- **PPU LLVM.** The opt-in guarded mode uses consistent code snapshots across guest aliases, CPU writes, SPU DMA and queued Vulkan writes. It can rebuild a changed LLVM module, switch the dispatcher to the new generation and retire the old generation after active calls return.
- **SPU LLVM and AsmJit.** Corrected code publication for concurrent requests, including relocated copies of the same block, and improved background promotion and wakeups. The opt-in isolated compiler moves LLVM translation to a helper and recovers from failed or stalled requests while the guest can use the fallback. The standard profile remains the default.
- **RSX and Vulkan.** Reuse compatible draw state and resolved vertex and fragment shaders. Reduce repeated shared-cache lookups and unnecessary render-pass transitions. Preserve FIFO command and semaphore ordering when handing work to the graphics queue.
- **RADV and VideoOut.** Updated the PS5 Mesa and Vulkan revisions. Completion tracking, swapchain buffer retirement and exact ZCULL report delivery now use the ordered native submit path. The profile keeps accurate occlusion where a title requires it.
- **Guest services.** An updated RPCS3 base and selected backports improve ISO/Joliet names, savedata and guest dialogs, shader loading, savestate coordination and zstd decompression. The changes preserve the per-title configuration and local update workflow.

This source release includes host regression coverage and draws on a PS5 gameplay test with a 4K profile and precise ZCULL. Performance is workload-dependent. Guarded PPU and isolated SPU have separate opt-in validation, and each target profile still needs its own console tests.

Follow the pinned dependency and build steps in the [README](https://github.com/Michele-M-Media/PS3-TO-PS5-LLVM-RPCS3-RECOMPILER/blob/v0.5/README.md).
