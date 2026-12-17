# OpenGL and Vulkan on the WDDM 2.0 GPU virtual address space

This is the P4 design. It covers the Windows shim, Panfrost Gallium's Bifrost
job manager, and PanVK's Bifrost job manager. Clients: `m5test virt`, and
since 2026-12-13 the shim's D3DKMT device (Mesa `vita-gpummu-umd`,
`include/win32-compat/malikm_drm.c`, "GPU virtual addressing"; PanVK passes
in shape 1, WDDM2.md 10.2). Panfrost and PanVK are unchanged: the shim maps
each BO when it is created and keeps every BO resident, so no per-job BO
list is needed yet. The adapter's private `MW_UMD_ADAPTER_INFO.VirtualMode`
field selects the backend. Read the field only after checking the magic and
returned size. The adapter can report WDDM 2.0 with physical addressing.

The physical UMDs shipped with 2748 cannot run through this interface.
The first hardware check is adapter bring-up in a recoverable test environment
with separate display access. The virtual client is the first rendering
check once the P3 paging and fence gates pass. Desktop acceleration needs the
virtual D3D UMD integration as well.

## Interface and resource lifetime

1. Resolve the WDDM 2.0 entry points when `VirtualMode & MW_VIRTUAL_ADDRESSING`. Open a
   `D3DKMTCreateContextVirtual` context on node 0, engine affinity 1, with
   `MW_VCONTEXT_CREATE { MW_VCONTEXT_MAGIC, MW_ABI_VERSION }`. Allocate a
   resident 4 KB buffer with a GPU VA for the SubmitCommand DMA address.
   Keep the allocation and its VA alive through the final fence.
2. Create allocation handles with the existing private allocation format.
   A BO's address comes from `D3DKMTMapGpuVirtualAddress`; retain the
   allocation handle, VA, size, residency state and outstanding fence
   values. Restrict user mappings to [32 MiB, 4 GiB) initially, with
   4 KiB granularity. Reserve 16 MiB-aligned executable windows with
   `D3DKMTReserveGpuVirtualAddress` and map code without crossing a window.
   Set WDDM write and execute permissions according to each BO's use. Use
   `D3DKMTFreeGpuVirtualAddress` at destruction after the last GPU access.
3. Use one paging queue per WDDM device. Track map and MakeResident paging
   fences and wait for both before submitting work that uses a BO. Keep
   per-BO residency and pin the in-flight set. On trim, evict idle,
   re-creatable resources first via `D3DKMTEvict`; keep executable windows
   and allocation handles reusable, and remap or make resident before use
   as required by the OS. Report an allocation failure when the requested
   set cannot fit the current budget. Receive budget changes with the
   Windows video-memory budget query and notification APIs and let VidMm
   own the system-memory budget.
4. Submit each set of up to `MW_MAX_COMMANDS` job chains with
   `D3DKMTSubmitCommand` and the context's handle in `BroadcastContext`.
   `Commands` is the context's resident DMA buffer VA. The private payload
   is exactly the magic, count, and that many `MW_COMMAND` entries.
   Each entry carries `MW_CMD_JOB` (or `MW_CMD_JOB_TIMESTAMP` for a chain
   that writes a GPU timestamp, when `VirtualMode` has
   `MW_VIRTUAL_TIMESTAMP`: 2833 and later), slot 0 for fragment or slot 1 for
   vertex/tiler/compute, and the GPU VA of an 8-byte-aligned job header.
   Preserve input synchronization, chain ordering and errors when a batch
   takes several calls. The virtual submission has no allocation or patch
   list; keep the original per-job BO list in user mode for residency
   and lifetime tracking.
5. Maintain a per-context monitored timeline. Use the WDDM 2.0
   `D3DKMTSignalSynchronizationObjectFromGpu2` ordered signal packet after
   submitting the final chain and `D3DKMTWaitForSynchronizationObjectFromCpu`
   for a CPU consumer. The KMD's notification for a packet and the
   application-visible monitored value have different roles. Confirm the
   signal path on 22631 before routing real UMD submissions to it. Publish
   a BO's most recent reader/writer fence when queued; an unsignalled wait
   or device error must propagate to the caller. For CPU maps use
   `Lock2`/`Unlock2` after the BO's fences, with GPU cache visibility
   verified for WC and any future cached mapping. Avoid global GPU-idle
   polling. Allow per-context fences to be exchanged with shared BOs
   through documented synchronization objects.
6. For a presented image use the existing display-facing primary
   allocation. Keep its aperture mapping and per-process virtual mapping
   separate. Preserve the copy-present path until P6 validates the
   handle/MDL and scan-out lifetime through device removal and hotplug.
   Imported/shared images get a GPU VA per process; retain the backing
   allocation while any mapping or outstanding fence references it.

## Files and functions

| Where | P4 change |
| --- | --- |
| `include/maliwddm_abi.h` | Use the shared create and submit records; keep exact payload size and down-level adapter-info size checks. |
| `win32-compat/malikm_drm.c` | Dispatch in `wddm_ioctl` using the adapter info. Add the virtual create path beside legacy context creation, thunk resolution beside the existing `KMT_FN` table, GPU-VA bookkeeping beside the BO table, and a virtual submit path beside `w_render_inner`/`w_render`. Extend `w_create`, `w_destroy`/`w_destroy_n`, `w_make_resident`, `w_lock`/`w_unlock`, BO import/export and syncobj emulation to use the residency, map and fence lifecycle above. Route the VA lookup currently using `MW_ESCAPE_ALLOC_INFO` through the virtual map record. Translate trim and device loss to the existing DRM-facing return values. |
| `src/gallium/targets/wgl/wgl.c`, `src/gallium/targets/wgl/meson.build` | In `wgl_panfrost_create_screen`, select the same shim backend for both WGL and the existing GDI present integration. The OpenGL ICD uses KMT thunks directly. Add the updated shim and architecture-specific ICDs to the existing targets. The driver tree carries the integration in `mesa-patches/0060-wgl-panfrost-on-the-maliwddm-adapter.patch`. |
| `src/gallium/drivers/panfrost/pan_device.c`, `pan_bo.c`, `pan_job.c`, `pan_jm.c` | Set the WDDM VM policy when opening the device. Make `panfrost_bo_create` and BO import/bind consume mapped VA. Keep `panfrost_batch_submit` and its JM submission path passing the complete BO set so the Windows backend can hold residency. Use per-BO timeline waits for maps and recycling of BOs. |
| `src/panfrost/lib/kmod/pan_kmod.c`, `panfrost_kmod.c` | Preserve the BO alloc/map/import and VM-bind abstractions. Wire the Windows JM implementation used by `panfrost_kmod_submit` to the virtual shim, including Windows map/bind failures and syncobj behavior. |
| `src/panfrost/vulkan/jm/panvk_vX_gpu_queue.c`, `src/panfrost/vulkan/panvk_device_memory.c`, `panvk_buffer.c`, `panvk_image.c`, `panvk_priv_bo.c` | In `panvk_queue_submit_batch` and `panvk_per_arch(gpu_queue_submit)` use the same Windows JM backend. Make descriptor-visible addresses reflect the map from the BO and VM bind paths, including suballocations. Preserve Vulkan binary/timeline semaphore and fence semantics and propagate device loss. |
| Windows WSI and the `win32-compat` present code | Track per-frame residency and last writers for the scan-out/copy BO. Keep WSI's GDI/copy fallback and present lifetime checks. Validate x86, x64, ARM64, and ARM64EC loader and ABI combinations. |

The Mesa paths above refer to the Windows staging line in
`graphics/vulkan/panvk-gs/mesa-2711`. The shim exists both in the standalone
driver and in the Mesa Windows integration. Patch the source actually
compiled for each packaged architecture and keep the copies synchronized.
D3D's runtime callback backend and advertising `D3DWDDM2_0` are P5.

## Work and exit criteria

- Shared shim, mapping/residency, trim and fence path: 2-3 person-weeks.
- WGL/Panfrost integration, shared BOs, copy present and regression tests:
  2-3 person-weeks.
- PanVK JM integration, Vulkan sync/lifetime validation and multi-architecture
  testing: 2-3 person-weeks.
- Start the integration after the corrected KMD and `m5test virt` can
  establish a working 22631 timeline. Gate on shape 0 physical-mode runs,
  two independent virtual processes, eviction and reuse, and repeated
  device/context teardown. Add per-application tests for OpenGL and Vulkan
  rendering, synchronization and presenting before package rollout.
