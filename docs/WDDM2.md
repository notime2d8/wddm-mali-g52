# WDDM 2.0 in maliwddm

maliwddm reports WDDM 2.0 by default and falls back to WDDM 1.3 by itself
when a 2.0 boot does not reach a confirmed desktop. This page says how the
2.0 driver works, how to force 1.3, what is known to be wrong, and how to
collect evidence when a 2.0 boot fails.

Settings: see [SETTINGS.md](SETTINGS.md). The WDDM version switches
(`WddmProbe`, `Wddm2*`, `Probe*`) live in
`HKLM\SYSTEM\CurrentControlSet\Services\maliwddm\Parameters`, not in the
device's Device Parameters key, and are read in DriverEntry, so each change
needs a full reboot. History: [history.md](history.md).

Section numbers are those of the original design study, because code
comments cite them; sections that were cut leave gaps.

## 1. Status and the options

| | State |
|---|---|
| WDDM 2.0, physical mode (`Wddm2Shape` 0) | the default since 2026-11-24. LogonUI and the desktop on HDMI, GPU jobs through WDDM, dxdiag "Driver Model WDDM 2.0", feature level 10_1, the Task Manager GPU page. Board-tested on the JLCLab (LCKFB) TaishanPi 3M |
| WDDM 1.3 | `WddmProbe` 0x1300, or after a fallback. No Task Manager GPU page |
| WDDM 2.0 with GpuMmu (`Wddm2Shape` 1) | the RG Vita Pro build's default since 7.11.47.2874 (the INF sets `Wddm2Shape` 1 unless a value is there): per-process GPU address spaces on AS1-AS7, so a GPU fault stops only its program. The Vita Pro's Mesa user-mode drivers (`mesa-vita`) run on virtual contexts; the older physical-mode UMDs cannot (section 10.2) |
| WDDM 2.1 to 3.1 | the probe can report them (`wddm-probe set 2100` ... `3100`); not a goal (section 3.3) |

Shape 1 was brought up with a recoverable test setup and display access
independent of the Mali render UMD (the adapter first, then GPU jobs
through the virtual test client once the paging and fence gates passed,
then the desktop); section 10 has the gates and the results.
`wddm-probe set 2000 phys` puts a board back in physical mode.

The options the 2026-11-21 study weighed, and where each ended:

- **(a) IoMmu model:** not possible. It needs a system IOMMU with PASIDs.
  The RK3576 has no SMMU, the GPU node has no `iommus`, and the Mali has
  its own MMU.
- **(a') WDDM 2.0 in physical mode:** what ships (P1).
- **(b) WDDM 2.x with GpuMmu on the Mali MMU:** phases P2 to P7, not done.
  Estimated 16 to 26 person-weeks.
- **(c) WDDM 1.3 plus a D3D11.1 UMD with the video DDI:** the UMD work,
  [D3D11-UMD.md](D3D11-UMD.md). Estimated 12 to 24 person-weeks, decode
  excluded. It does not need WDDM 2.x.
- **D3D12:** 50 to 100 person-weeks; no open D3D12 UMD exists to start
  from. Not planned.
- **WDDM 3.x:** no gain on this board. 23H2 knows at most 3.1, every 3.0
  and 3.1 feature is optional, and none has hardware here.

What 2.0 gives here, compared with 1.3: the Task Manager GPU page with
per-process GPU use, and the performance counters that need 2.4 queries
([PERFDATA.md](PERFDATA.md)). What only GpuMmu (b) would give: per-process
GPU isolation (today any process can read another's GPU memory by
address), 32 GB of GPU VA per process instead of about 4 GB shared, more
than 1 GB resident, and faults charged to one context instead of a GPU
reset for everyone. Neither changes frame rates much: GPU-bound work is
limited by the clock.

## 2. How the 2.0 driver works

The configuration is fixed in `drivers/maliwddm/wddm2plan.h` (`Mw2Plan`),
checked by `tests/wddm2-host` (section 15):

- **Version:** `DXGK_DRIVERCAPS::WDDMVersion` 0x2000 and DDI interface
  0x5023. At 0x1300 the driver is the old 1.3 driver: one node, segment
  flags 0x5, the 1.3 DDI table (interface 0x4002), no arming, no journal.
- **Memory model:** physical mode. Allocation and patch lists as at 1.3,
  `VirtualAddressingSupported` 0, one 1 GB aperture segment. The Mali uses
  one address space (AS0) and one VA range, 32 MB to 4 GB, for all
  processes.
- **Nodes:** two. Node 0 is the 3D node (the Mali). Node 1 is a COPY node
  and the paging node (`PagingNodeIndex` 1). Its paging buffers are done on
  the CPU while they are built, and its submissions complete at once.
- **Segment flags at 2.x:** 0x88005, that is aperture, CPU visible,
  application target and the local budget group. dxdiag then shows
  "Dedicated Memory 0 MB, Shared Memory 1024 MB"; the dedicated figure
  follows the segment type.
- **DDIs a 2.x driver must have:** `CalibrateGpuClock` (GPU time modelled
  as the performance counter) and `SetStablePowerState` (nothing to pin),
  `CollectDiagnosticInfo` (only registered at 2.6 and above),
  `SupportPerEngineTDR` with ResetEngine, QueryEngineStatus and
  QueryDependentEngineGroup, `CancelCommandAware`, `MultiEngineAware`.
- **Handles:** OpenAllocation and the ALLOC_INFO escape resolve
  allocations with `DxgkCbAcquireHandleData`/`ReleaseHandleData`. At 2.x
  the 1.x `DxgkCbGetHandleData` returns NULL.
- **Rotation:** every path updated in EnumVidPnCofuncModality carries
  Offset0 as well as the rotations (0x1F, not 0xF).
- **Residency:** the UMD makes every buffer resident as it creates or
  opens it (section 16.10).
- **Escape `MW_ESCAPE_WDDM`:** returns the WDDM version and
  `MW_WDDM_NEEDS_RESIDENCY` at 2.x. A 1.3 KMD refuses the code.

### The fallback

Decided in `Mw2BootDecide` (`wddm2plan.h`), run in DriverEntry:

- Every 2.x boot arms itself first: `WddmProbeArmed` is written, flushed
  and read back. If it does not read back, the boot is 1.3 and
  `WddmProbeArmFailed` says so.
- The watchdog thread confirms the boot at PASSIVE_LEVEL after 60 renders,
  10 flips or presents, 20 s up, no DDI stuck and fewer than three TDRs.
  It then clears `WddmProbeArmed` and writes `WddmProbeConfirmed`.
- An armed boot records how far it got in `WddmProbeStage`: 1 armed, 2
  started, 3 presented (10 flips or presents), 15 TDR storm (three TDRs
  before the confirm).
- The next boot judges an unconfirmed one by its stage. Stage 1 or 2 (no
  frame) and stage 15 count as failures (`WddmProbeHardMisses`). Stage 3
  (frames, then nothing: a power cut, a reset, a later crash) counts as a
  miss (`WddmProbeSoftMisses`). `WddmProbeLastMiss` holds the class: 1 no
  frame, 2 TDR storm, 3 frames then no confirm.
- **The default** falls back after two failures in a row, or three
  unconfirmed boots of any kind in a row. A confirmed boot clears both
  counts.
- **An explicit `WddmProbe`** is one-shot: one unconfirmed boot falls back
  whatever its stage, and the value is deleted.
- **A fallback holds per build, with retries:** the default stays at 1.3
  (`WddmProbeResult` 6) for three boots, the fallback boot included, then
  retries 2.0 once (armed as usual). A retry that confirms deletes the
  fallback (`WddmProbeFellBack*`, `WddmProbeBackBoots`,
  `WddmProbeRetries`). One that does not, whatever its stage, is back at
  1.3 on the next boot, and the wait doubles: 6 boots, then 12. After
  three failed retries the build stays at 1.3. `WddmProbeBackBoots` counts
  the boots at 1.3 of the wait, `WddmProbeRetries` the failed retries.
  Another package, `wddm-probe default` or `wddm-probe set` start afresh.
  `WddmProbe` 0x1300 and `WddmProbeKeep` 1 are never retried or counted.
- On a fallback the driver writes `WddmProbeFellBack` (the version),
  `WddmProbeFellBackBuild`, `WddmProbeFellBackBoot` (the journal to read)
  and `WddmProbeFellBackReason`:

  | Reason | Meaning |
  |---|---|
  | 0 | not a fallback |
  | 1 | two 2.0 boots in a row showed no frame |
  | 2 | two 2.0 boots in a row failed, the last a TDR storm |
  | 3 | three unconfirmed 2.0 boots in a row |
  | 4 | an explicit `WddmProbe` never confirmed |
  | 5 | not a fallback: `WddmProbe` 0x1300 asks for 1.3 |

`WddmProbeResult` (in the device trace): 0 1.3 wanted, 1 a 2.x version in
effect, 2 fell back, 3 a value that is no WDDM version, 4 no service key
path, 5 arming failed, 6 stayed at 1.3 after an earlier fallback with this
build.

Known limit: a bugcheck before the first frame and a power cut before the
first frame look the same, so two power cuts in the first seconds of two
boots fall back. The retries above bring 2.0 back on their own;
`wddm-probe default` does it at once.

### Switching version

From an administrator prompt (`tools/windows/wddm-probe.cmd`, in the
package), then a full reboot:

| Command | Effect |
|---|---|
| `wddm-probe off` or `wddm-probe set 1300` | force 1.3 (`WddmProbe` 0x1300); `off` also removes the boot-time ETW capture |
| `wddm-probe default` | delete `WddmProbe` and the fallback values: back to the 2.0 default |
| `wddm-probe set 2000 [phys\|gpummu] [uart] [nobudget] [nonlocalbudget] [nopowerddi] [norotoffset] [gethandledata]` | a 2.0 probe with the full journal and a boot-time DxgKrnl ETW capture to `C:\mali\probe\` |
| `wddm-probe keep <v> ...` | the same without the one-shot fallback (`WddmProbeKeep` 1), only for a version already seen to start |
| `wddm-probe watch` | the watchdog on a forced 1.3, as a baseline (`Probe1300` key) |
| `wddm-probe check` | after the reboot: writes `C:\mali\probe\probe-<time>.txt` with everything below |

Or by hand:

```
reg add HKLM\SYSTEM\CurrentControlSet\Services\maliwddm\Parameters /v WddmProbe /t REG_DWORD /d 0x1300 /f
```

The `set` flags reproduce the failures of section 16: `nobudget`
(`Wddm2Budget` 0), `nonlocalbudget` (`Wddm2LocalBudget` 0, bugcheck 0x7E),
`nopowerddi` (`Wddm2PowerDdis` 0, start refused), `norotoffset`
(`Wddm2RotOffset` 0, bugcheck 0x113), `gethandledata`
(`Wddm2AcquireHandle` 0, black screen).

Never test with `pnputil /restart-device` or a hot install: the loaded
image is kept and dwm wedges.

## 3. Versions above 2.0

dxgkrnl does not use the version number to pick features, but it checks at
StartDevice that the caps and DDIs a reported version requires are present,
and fails the adapter otherwise (event 549 in the DxgKrnl Admin log names
the reason). On Windows 11 ARM64, `WDDMVersion` 0x2300 or higher makes
dxgkrnl tear down a lost VidPN source instead of pausing it, and 0x2200
hung at LogonUI on a G615 driver. 2.0 is the target.

### 3.3 WDDM 2.1 to 2.9

| Version | Documented mandatory | Relevance here |
|---|---|---|
| 2.1 | UMD callbacks (`pfnReclaimAllocations3Cb`, `pfnSyncTokenCb`), driver-store install, NV12 camera frame sharing | mostly UMD; NV12 sharing may block 2.1 |
| 2.2, 2.3 | none | none |
| 2.4 | none; GPU paravirtualization optional | dxgkrnl asks QAI 26 and 27 (performance caps, GPU version) from 2.4 on and validates node metadata flags from interface 0x9000: [PERFDATA.md](PERFDATA.md) section 4 |
| 2.5 | none documented; possibly a hidden GPU-PV rule | unknown |
| 2.6 | `DxgkDdiCollectDiagnosticInfo` | registered by the driver at 2.6 and above |
| 2.7 | none; HAGS optional | HAGS impossible: Bifrost's job manager has no scheduling processor |
| 2.8, 2.9 | none | none |

GPU-PV (WSL GPU, Sandbox) needs GpuMmu, Hyper-V and, for WSL, a D3D12 UMD.
None is available here.

## 4. GpuMmu on Bifrost (shape 1)

Hardware: `MMU_FEATURES` 0x2823 (35 VA bits, 40 PA bits), 8 address spaces
(`AS_PRESENT` 0xff), 3 job slots. The legacy LPAE format always walks four
9-bit levels; leaves are `pa | 0x2C5` (bit 54 for no-execute), tables
`pa | 3`. Linux uses the legacy format on RK3576; the AArch64 MMU mode is
unproven on this SoC.

Shape 1 (`Wddm2Shape` 1) reports:

- `VirtualAddressingSupported` and `GpuMmuSupported`;
- `GPUMMUCAPS`: 4 levels, 48 bits, CPU-virtual page table updates,
  read-only and no-execute supported, no cache-coherent or zero PTEs;
- `PAGETABLELEVELDESC`: 9 index bits, 4 KB tables, 4 KB alignment (0 makes
  dxgmms2 divide by zero), system memory segment 0;
- `InternalGpuVirtualAddressRangeStart/End` below 2^35, so VidMm's own
  addresses (monitored fences) stay in what the G52 translates;
- CreateProcess, DestroyProcess, SetRootPageTable, GetRootPageTableSize
  and SubmitCommandVirtual. CPU-virtual page-table updates write Mali
  entries and clean the CPU cache before returning. VidMm is asked to keep
  the affected address space idle for these updates.

`SubmitCommandVirtual` binds the process's VidMm root to one of AS1-AS7
(free, or the least recently used idle one, as Linux `panfrost_mmu_as_get`),
writes `TRANSTAB`/`MEMATTR`/`TRANSCFG`, and starts the job on that AS. AS0
stays reserved for physical mode. In shape 1 the job manager is a single
serial queue: `JobSlotOverlap` ([PERF.md](PERF.md#two-job-slots)) is not
used, so only one chain, and one process's address space, runs at a time.
Paging submits flush the bound roots from their private records before
completing the copy-node fence. Primaries keep their aperture mapping
(`AccessedPhysically`) for the display and scan-out paths, so `scanout.c`
keeps getting their MDL. See [WDDM2-VIRTUAL-UMD.md](WDDM2-VIRTUAL-UMD.md)
for the userspace contract and integration work.

## 10. Phases

| Phase | What | State |
|---|---|---|
| P0 | host tests of the GpuMmu pieces | folded into `tests/wddm2-host` |
| P1 | the probe: report 2.0 in physical mode | done; the default |
| P2 | GpuMmu in the KMD with one test client (`m5test virt`); sets `VirtualMode` in the UMD adapter info | host implementation, device validation pending |
| P3 | isolation, residency and monitored fences | gates below: all pass on the host (`tests/vqueue-host`); on the Vita 2026-12-13 (10.2): adapter starts, virtual jobs pass in one and two processes, PTE units settled (I2). a GPU page fault reaches only its context (10.2). 22631 answers ADAPTER_RESET_REQUIRED with an adapter reset and recovers (I1, 10.2). Left: paging fills/transfers under memory pressure (G2), a desktop in shape 1 (needs the user-mode drivers) |
| P4 | the shim, PanVK and the OpenGL ICD in virtual mode | shim done for the D3DKMT device (Mesa `vita-gpummu-umd`); PanVK and OpenGL pass in shape 1 with GPU timestamps on 2833 (10.2). Windows are shown by the CPU present until P5; trim and eviction open |
| P5 | the D3D UMD on virtual contexts | done through the shim and the runtime's WDDM 2.0 callbacks, the DDI unchanged (Mesa `vita-gpummu-umd`): dwm and Direct3D programs render in shape 1 (10.2) |
| P6 | primaries in the aperture, scan-out | the desktop scans out in shape 1 (2840, look confirmed, 10.2); Direct3D, OpenGL, Vulkan and VLC run on 2849; video look, sleep and a TV confirmed by the user; DirectFlip not checked |
| P7 | version number, `CollectDiagnosticInfo`, soak | not started |

### 10.1 The P3 gates

What has to hold before `m5test virt` may run GPU work on a device
(review of 2026-12-03; rebased onto the shipping
line as `vita-gpummu`, 2026-12-10). Host = `tests/vqueue-host` runs the
production code against a simulated G52; device = only a board can say.

| Gate | What | State |
|---|---|---|
| B1 | a rejected or malformed submission completes in fence order, never out of order or by bugcheck | done, host. Graphics node: `DMA_PAGE_FAULTED` with STATUS_INVALID_PARAMETER in order; the context faults after. Copy node: `SubmitCommandVirtual` never fails a paging packet. A malformed buffer or an operation not carried out (marker root -1) is accepted and held with every later copy-node packet: never completed as if done; node 1's TDR (`MwResetEngine`) aborts the held fences, or an adapter reset ends the hold. A full graphics queue returns INSUFFICIENT_DMA_BUFFER as shape 0 has always done |
| B2 | an MMU fault masks and disables its AS before the chain is stopped | done, host (UPDATE to root 0 before the stop, no GPU reset, the other process runs on) |
| I1 | no paging fence completes while a stale translation is reachable | done, host. Idle AS whose flush times out: quarantined, fence completes. Busy AS: translation off, the chain hard-stopped and faulted with `DXGK_PAGE_FAULT_ADAPTER_RESET_REQUIRED`, nothing starts, the paging fence held. Any GPU reset ends it: node 1's TDR starts the GPU over with node 0's queue kept and aborts the held fences; node 0's TDR completes them in order; an adapter reset drops them. Device (10.2): 22631 answers the flag with an adapter reset (event 4101) and virtual jobs run again |
| I2 | PTE address units confirmed before any virtual job | done, device: `DXGK_PTE.PageAddress` is a page number (`Wd_PteUnits` 0xFFFFFFFF). No MDL sample came (no aperture view); one leaf read against the RAM map settles it (RAM from 1 GB, the readings never overlap). Byte units keep jobs refused |
| I3 | an AS bind never spins at DIRQL | done, host (yields, resumes from the 1 ms poll, faults after 5 ms, quarantines) |
| I4 | the first shape 1 check uses an independent display path | doc only (section 1) |
| I5 | copy-node scheduler packets retire | done (`MwCopyNodeSubmit`) |
| I6 | job and bind failures reach dxgkrnl as page faults | done, host (MMU, job fault, bind timeout, unverified units) |
| G2 | virtual fill, transfer and page-table copy where the 2.0 caps let VidMm send them | not carried out, and held (B1), so a missing one costs a TDR, not wrong data. With one system-memory aperture segment VidMm should not need them; the per-operation counters in the probe key (`Pg_<n>`, `PgRefused_<n>`) say what 22631 sends. Device, desktop and m5test: only map/unmap (5, 6) and page-table updates/TLB flushes (11, 12); nothing refused or held |
| G3 | monitored fences visible before the notification | done, host, for what P3 uses: `m5test virt` signals through the scheduler, where dxgkrnl writes the value after the packet's `DMA_COMPLETED`, which comes from the chain's interrupt after its end-of-chain cache clean (`JS_CONFIG_END_FLUSH_CLEAN_INVALIDATE`). GPU-written fences (`MONITORED_FENCE_SIGNALED`) belong to the P4 UMD |
| G4 | the production DDIs driven with stubs: overlapping processes, timed-out binds, process exit, fault containment, fence order, preemption | done, host (`tests/vqueue-host`, section 15). Residency trim and eviction above 1 GB: not modelled (VidMm's side) |
| G5 | shape 0 unchanged | done, host: `make -C tests/vqueue-host identity BASE=<rev>` writes the same registers and sends the same notifications as the shipping line (ae3eb47, 49 events); shape 0 forces nothing new (`JobSlotOverlap` is off only in shape 1). Device: 2829 in shape 0, desktop as on 2828 (user, 2026-12-13); 2832 in shape 0, desktop normal (user) |

### 10.2 The first shape 1 boot on the RG Vita Pro

Package 7.11.47.2829 (`vita-gpummu-card`: the card's kernel 1f3eddc plus
this branch; every user-mode file is 2828's) carries `wddm-probe.cmd`.
The independent path of I4 is SSH, and the probe's one-shot fallback.

1. Shape 0 parity (G5): install 2829 live, then desktop, a window drag and
   a video as on 2828. `wddm-probe check` for the baseline.
2. `wddm-probe set 2000 gpummu`, full restart. Read with `wddm-probe check`:
   section 1 (confirmed or fell back), 2b (`Pg_<n>`, `PgRefused_<n>`,
   `Wd_CopyHolds`, `Wd_PagingHeld`), 2c (event 549), 4 (driver model).
   The production user-mode drivers cannot run in shape 1: their jobs
   fault, or their contexts are refused with `virtonly`. A dark or flashing
   panel is expected; the question is whether the adapter starts.
3. If jobs fault in a loop: `wddm-probe set 2000 gpummu virtonly`, restart.
4. `wddm-probe default`, full restart: back to shape 0.

Results, 2026-12-13 and 14 (Windows 11 22631, packages 2829 to 2833):
- Shape 0: 2829 and 2832 desktop normal (user). Live installs blank the panel
  for a moment.
- Shape 1 boot: the adapter starts, WDDM 2.0, nothing stuck, no 549.
  The panel stays dark with no sign-in sound: every desktop context is
  virtual and the user-mode drivers do not create virtual contexts
  (`CreateContext` refused 21 times, `Wd_PhysicalRefused` 0). Step 3 is
  not needed: 22631 asks for no physical contexts in this mode.
- `m5test virt` (SSH): 2829 refused the job (units unverified, no MDL
  sample); 2830 read page numbers from the RAM map; 2831 decoded them but
  waited for eight leaves; 2832: PASS. `m5test virt pair`: both processes
  pass at the same VA. `m5test virt fault`: 22631 refuses the no-access
  reservation (0xc000000d). Since 2026-12-14 it then writes to a VA that
  was never mapped: on 2833 the context gets a write fault at that VA
  (`D3DKMT_DEVICESTATE_PAGE_FAULT`, flags 0x1, no reset flag), twice in a
  row with a passing `m5test virt` before, between and after, and once
  while a second process held the same job VA and then passed. Device
  status OK, no display or TDR event, `Wd_Stuck` none.
- I1 on the device, 2026-12-14 on 2834 (`wddm-probe set 2000 gpummu
  stuckflush` = `Wddm2TestStuckFlush` 1, then `m5test virt reset`: a chain
  of 4 million jobs runs while a second mapping makes VidMm flush the
  process's address space, and the driver treats that flush as timed
  out). 22631 answers the fault with `ADAPTER_RESET_REQUIRED` and the
  held paging fence by resetting the adapter within about a second:
  event 4101 ("stopped responding and has successfully recovered"), the
  test's device reads execution state 2 (reset) and its page-fault query
  fails with STATUS_DEVICE_REMOVED, the paging fence completes,
  `Wd_CopyHolds` +1, one GPU reset. `m5test virt` passes right after.
  Twice out of twice with the long chain; a 64 MB chain once ended before
  the flush (no reset, nothing wrong). A job that links to itself is
  refused by the GPU (job status 0x58), which the driver reports as an
  ordinary job fault.
- Desktop in shape 1, 2026-12-14 (2835 to 2837, Mesa `vita-gpummu-umd`
  311ea180: Direct3D devices create virtual contexts through the runtime's
  callbacks; `MW_UMD_ADAPTER_INFO.VirtualMode` picks it):
  - 2835 (2834's kernel): dwm, LogonUI and a Direct3D test bind "virtual
    context" and render (330 jobs, none failed, dwm no longer crashes),
    but the panel stays dark: the session has no display mode (WinDisc
    1024x768, no primary, no flip). The kernel refused win32k's GDI
    context (flags 0x6: GdiContext and VirtualAddressing, no private
    data) as it refuses every virtual context without `MW_VCONTEXT_CREATE`.
  - 2836 accepts the GDI context: bugcheck 0x3B (0xC0000005) about 8 s
    into the boot, and the one-shot fallback takes the next boot to 1.3.
    2837 (presents read `DXGK_PRESENTALLOCATIONINFO`, no address space
    for a submission without chains): the same bugcheck. The boot journal
    (`Services\maliwddm\Probe\Boot<n>`) ends at "CreateContext: node 0
    engine 1 flags 0x00000006" on the GDI device (CreateDevice flags 0x2)
    with no driver call after it, so the fault is in dxgkrnl after
    CreateContext returns. No dump: the card has no page file.
  - Cause, from the crash note (below): dxgmms2's
    VIDMM_DMA_POOL::CreateDmaBuffer (rva 0x85ad8 in 22631.7714) follows a
    null global allocation. A GDI context's DMA buffers are mapped into
    the GPU address space, so they must be allocations of a segment; with
    `DmaBufferSegmentSet` 0 (system memory) there is none. 2839 answers
    segment 1 for the virtual GDI context: shape 1 boots, CommitVidPn 1,
    525 flips and 523 presents in the first minute, dwm 940 virtual
    submissions, no failed job, `m5test virt` passes beside it.
  - Crash note: the card writes no dump (volmgr 161, page file present).
    On a probe boot a bugcheck callback (probe.c) writes the code,
    parameters, the 0x3B context's pc/lr/x0-x7, the frame chain and module
    bases into the firmware variable `MaliCrash`; read it from the
    variable store on the card (offset 0x1550000) after the restart.
  - The one-shot fallback's confirm counted physical renders only;
    virtual 3D submissions count from 2840. 2840: live install in shape 1
    kept the desktop (dwm restarted), two restarts in a row stayed in
    shape 1 (`WddmProbeConfirmed` 0x2000), desktop look confirmed by the
    user on 2839.
  - Programs, 2026-12-14, 2841 to 2849 (UMDs from Mesa `vita-gpummu-umd`
    311ea180 since 2841):
    - A second 0x3B at the same dxgmms2 spot when a Direct3D program
      presented (D3DKMTPresent builds its DMA pool lazily for a user
      context): 2841 answers segment 1 for every virtual context.
    - `MwCancelVirtualBind` quarantined the slot of every abandoned bind:
      all seven slots were gone within a minute, every submission faulted
      STATUS_DEVICE_BUSY, dwm left with 0x8898008d every 20 s and Explorer
      made devices in a loop. 2842 quarantines only a bind that timed out.
    - Under load (Heaven) flushes of idle slots ran over the 50 us command
      budget and five of seven slots were quarantined in 20 minutes. 2849:
      1 ms per command, and a quarantined slot whose command has ended is
      used again (`Wd_AsHealed`). After it `Wd_AsUnusable` stays 0.
    - Window (blt) presents were dropped, the window black: (a) only
      `AccessedPhysically` allocations get MAP_APERTURE_SEGMENT, so 2843
      sets it for every allocation; (b) dxgkrnl leaves NumSrcAllocations
      and NumDstAllocations 0 for these presents and passes
      DXGK_PRESENTALLOCATIONINFO entries (32 bytes) in the fixed slots, 1
      the source and 2 the destination. Reading them as 24-byte
      DXGK_ALLOCATIONLIST took a non-handle for the destination and
      stopped the Vita (2846). 2848 reads the 32-byte slots and uses a
      handle only if it is one of the live allocations.
    - Results on 2848/2849 in shape 1: Heaven Direct3D 11 (x86, maliumd)
      2.5 fps score 63 (shape 0: 2.4/59); Heaven OpenGL 4.0 fps score 100
      (4.1/103); dEQP-VK sample 338/338 and wsi.win32 swapchain 10 pass, 1
      not supported, through the installed ICD; VLC 1080p HEVC 8-bit and
      10-bit play with d3d11va (1 and 3 late pictures); no failed job, no
      fault, dwm never restarted.
    - A live install re-arms the one-shot fallback: set the probe again
      (`wddm-probe.cmd set 2000 gpummu`) after the install and before the
      restart, or the next boot is 1.3. One forced restart after a live
      install hung (2844).
    - Rare job faults (0xC0000483, a translation fault in dwm, SearchHost
      and others; the device was removed and remade, nothing visible),
      seen once in Heaven and after the user's sleep and TV checks, then
      on demand by opening and closing Start, Search, quick settings and
      task view. 2850-2853 record the faulted job (`Wd_Flt*`: image, slot,
      Jc, age) and search a history of UPDATE_PAGE_TABLE operations for
      the address: every time it had been unmapped 0.1 to 4 s before and
      its entry was 0. The shim's address trace (`C:\mali\vatrace`, 2854)
      showed why: a runtime resource's allocation that Panfrost closed
      before malikm_shared_destroy went without wvirt_unmap, so its entry
      stayed in the device's address list; VidMm gave both the handle and
      the range out again, and the next unmap of the handle found the old
      entry first and freed a range another buffer had by then. Mesa
      `vita-gpummu-umd` ac62a0b7 drops an entry whose handle or range
      comes back; 2855 (maliumd arm64, x64, x86 from it): four runs of the
      loop, 55738 jobs, no fault (before: faults from the second run on).
    - 2851 also flushes a bound address space after its tables gained
      entries (`PtGen`, as Panfrost does after a map). It was not the
      cause of the faults; kept.
    - 2856: the test code (page-table update history, `C:\mali\vatrace`)
      is out; malivk and maligl have the stale-entry fix too. `Wd_Flt*`
      stays.
    - The "hung" restarts after a live install were slow ones: 4 min 10 s
      from the request to the shutdown, most of the time (the event log of
      December 14 has ten), against 15 s without an install. After the
      install dwm's render thread still created buffers on the device of
      the stopped adapter; each failed, and the shim then waited 10 s in
      wddm_idle for an event that is never signalled. dwm's window thread
      waited for that thread, winlogon for dwm. Mesa `vita-gpummu-umd`:
      w_wait_event looks at the device after 250 ms, and a device that no
      longer answers is not waited for (`lost:` in the log). 2857: dwm free
      after two live installs, the restarts after them down in under 10 s
      (before: 247 s on 2856), the loop 0 failed of 28719 jobs before the
      install; after it the desktop kept drawing (the fault counters are
      not written until the next restart).
    - 2858: compute shaders and unordered access views in maliumd (Mesa
      `vita-gpummu-umd` b2b80611); cstest and indirecttest pass on the
      installed driver in both shapes, arm64 and x64 programs. The restart
      after its live install hung for good (reset by the user after 5
      minutes): services and the event log were down 8 s after the
      request, the kernel's shutdown events are missing, so this is not
      the slow dwm above. Cause open. The next restart, without an
      install before it, took 43 s.
    - 2859: 11_0 by default, hull and domain shaders, multisampling (Mesa
      b8c0dce8), lowest backlight level 1. (BC textures are sampled by the
      GPU; maliumd's CPU decoder is only for a GPU without them.)
      cstest 60 of 61 through the runtime with no per-app key, arm64 and
      x64 (coverage-sample fails: SV_Coverage in a per-sample shader at
      triangle edges), indirecttest 10/10. The restart after its live
      install was clean (25 s down, 96 s until SSH).
    - 2860: Heaven with tessellation lost its device on 2859 to a
      translation fault: the padding between two patches' domain points
      can name a culled patch, whose coord_allocs entry was an earlier
      draw's (Mesa 0ad67e4c; cstest tess-stale faults on 2859, passes on
      2860). Clean restart. Heaven with tessellation still loses the
      device, now to MW_JOB_TIMEOUT_MS: one vertex/tiler chain over 2 s.
    - 2861: a draw's empty windows skip their jobs (Mesa 1d445b18): 1920
      patches at factor 1 took 19 ms, now 8 ms, at factor 4 35 and 24 ms.
      cstest 61 of 62 through the runtime, arm64 and x86 (coverage-sample).
      Heaven with tessellation still loses the device to the 2 s limit.
    - 2862: a batch takes no more draws after 4096
      patches (Mesa 7728e7d6); cstest tess-long loses the device on 2861
      and passes on 2862. Every user-mode driver is new (PERF.md, "Draw
      cost on the CPU"). Loaded directly: cstest 62 of 64 on arm64, x86 and
      x64 (caps and msaa cannot pass that way), dEQP-VK sample 338/338 on
      arm64. Installed: cstest 63 of 64 through the runtime, arm64, x86 and
      x64 (coverage-sample); OpenGL tests as on 2861; Vulkan on x64 and x86
      not run. Heaven D3D11 without tessellation 3.7 fps, score 93. With
      it: no time limit any more, but every split batch had a 128 MB
      varying heap, five failed to allocate and a job faulted
      (0x664003c3). The restart after the live install hung after the
      kernel's shutdown event, as on 2858 (reset by the user after 3.5
      minutes).
    - 2863: one varying heap for the context, a split after 1024 patches.
      Installed live, clean restart (103 s), cstest 63 of 64 on arm64, x86
      and x64 (coverage-sample). Heaven with tessellation drew its scene at
      1.0-1.6 fps, then in one run of two a job faulted writing at a page
      start (0x050003c3). Cause: a batch kept the scratch buffer of its
      first user, so a tessellation kernel's small one served the draws'
      bigger stacks. It also took 6 MB a batch (384 MB in Heaven).
    - 2864: scratch buffers belong to the context and
      grow; shader arrays keep indexed writes (all went to element 0).
      cstest tess-scratch faults with the old scratch code and passes now;
      all other cases pass loaded directly, except caps and msaa, which
      cannot run that way. maliumd only: OpenGL has the old scratch code.
      Installed live, clean restart (90 s), cstest 65 of 66 on arm64, x86
      and x64 (coverage-sample). Heaven with tessellation completes: 1.2 fps,
      score 30 (min 1.0, max 2.7), 112k jobs, none failed. Longest job 97 ms
      in Heaven, 1.9 s in cstest tess-large (2000 patches at factor 16 into
      stream output, 16 windows in one chain). The shutdown after the tests,
      with one clean restart since the live install, hung after the kernel's shutdown event, reset by the user.
    - 2865: a new job chain after every 4 windows of a
      tessellated draw (`jm_split_chain`). Longest chain, loaded directly:
      tess-large 0.49 s; tess-huge (384 patches at factor 64, drawn) 0.63 s,
      1.49 s on 2864. cstest 65 of 67 (caps, msaa) on arm64, x86 and x64.
      Past about 450 patches at factor 64 a batch's 128 MB varying heap is
      full and the rest of the draw is dropped, as before.
      Installed live; the restart after it hung after the kernel's shutdown
      event, reset by the user.
    - 2866: JobSlotOverlap for submissions of one context in shape 1.
      Installed live December 15: cstest 67 of 68 on arm64, x86 and x64
      (coverage-sample) with MALIKM_SLOT_OVERLAP unset and 1; Heaven with
      tessellation 1.3 fps, score 32 both ways; 737k jobs, none failed,
      longest 0.57 s. 2865's maliumd crashed dwm during the swap (null CPU
      pointer). The restart ended on the firmware's charge screen, which is
      dark: not a hang. Before that the UMDs were loaded directly:
      the tessellator writes points and indices in one pass (1920 patches
      at factor 8: 80.6 to 14.3 ms), min16float and RelaxedPrecision run in
      16 bits, Vulkan has VK_KHR_external_memory_win32 and
      VK_KHR_external_semaphore_win32. Shared buffers open by the size in
      the allocation's private data, since MW_ESCAPE_ALLOC_INFO is refused
      here: before, OpenGL's direct present fell back to the copy.
    - 2867 (2866's kernel driver, Mesa a335fbda): a tessellated draw's index
      counts are summed in parallel (PERF.md, "Tessellation"); a draw past
      the varying heap runs over several batches; a failed GPU allocation
      drops the batch instead of crashing; OpenGL's presenter waits with a
      high-resolution timer. Installed live December 15, dwm kept its pid,
      clean restart (87 s). cstest through the runtime: all but
      coverage-sample on arm64, x86 and x64. cstest loaded directly cannot
      pass caps and msaa: no kernel driver answers, so MSAA is off.
    - 2868 (Mesa 9ea64d62): a tessellated window's draw set up by
      panlib_v7_tess_draw instead of the indirect draw helper; pipeline
      statistics counted. Heaven fell from 36 to 29: it keeps 18 statistics
      queries running every frame, and 2868 read the indices of every
      indexed draw on the CPU and turned on the sample counter (late depth
      tests). Not for use; still in the driver store.
    - 2869 (2868's kernel driver, Mesa 199f94ca): the statistics without
      that cost: no pixel shader count, indirect draws and dispatches not
      counted, indices read only for strips. Installed live December 16,
      clean restart (93 s, WDDM 2.0 confirmed). cstest through the runtime:
      all but coverage-sample on arm64, x64 and x86, pstats included.
      Heaven with tessellation: score 38, 1.5 fps (max 4.3).
    - Video look and sleep (power key, short press and back) confirmed by
      the user on 2849, a TV on HDMI too. Not checked: DirectFlip, 4K.
- Copy node: every paging job completed; `Wd_CopyHolds` and
  `Wd_PagingHeld` 0. The restarts that hung after a
  live install: the slow ones above, fixed in 2857.
- PanVK on the virtual path (Mesa `vita-gpummu-umd` b547fe8c, the three
  shipping branches merged plus the shim's virtual mode; arm64, not
  packaged), 2026-12-13 on 2832: a 338-case dEQP-VK sample (every 20th
  case that passed in the r1 run: query pool, draw, transform feedback)
  passes 338/338 in shape 1 (109 s) and 338/338 in shape 0 on the
  physical path (119 s). Shape 1 counters after the run:
  `Wd_VirtSubmits3d` 0x1bce (0 before), `Wd_PtRefused`, `Wd_CopyHolds`,
  `Wd_PagingHeld`, `Wd_PhysicalRefused` 0. The installed drivers stay
  physical, so the desktop is still dark in shape 1 (P5).
- OpenGL and a Vulkan window on the virtual path (x64 test builds, Mesa
  `vita-gpummu-umd` 96175ac5), 2026-12-14 on 2833, the same in shape 1
  and shape 0: OpenGL 3.3 core context and probe pass, dual-source blend
  test 210 passes, Vulkan 1.4, geometry-shader test passes, a Vulkan
  window presents (58 a second vsynced, 583 unsynced). Shape 1 counters:
  `Wd_VirtSubmits3d` 0x122c, refusals and holds 0. On 2832 the shim had
  to hide GPU timestamps (OpenGL 3.2, Vulkan 1.3, a 3.3 core context
  failed): 2833 takes `MW_CMD_JOB_TIMESTAMP` on virtual submissions
  (`MW_VIRTUAL_TIMESTAMP`). In shape 1 both swap chains fall back to the
  CPU present: the DXGI present needs a Direct3D 11 device, and the
  installed Direct3D driver is physical (its 32 MB tiler heap fails with
  an `MW_ESCAPE_ALLOC_INFO` error in the program's output). P5 fixes it.
- Loading a test Vulkan driver: the loader ignores `VK_DRIVER_FILES` and
  `VK_ICD_FILENAMES` from an SSH session and from an S4U task, and takes
  the driver store's. `deqp-vk --deqp-vk-library-path=<dll>` with a
  forwarder DLL beside `deqp-vk.exe` that exports `vkGetInstanceProcAddr`
  as `<driver>.vk_icdGetInstanceProcAddr` works (Windows resolves the
  forward from the program's folder).

## 12. What dxgkrnl requires of a 2.0 driver

Found on hardware by Jamie (`claude-g615`, Mali-G615) and mr4g
(`codex-g610`, Mali-G610 on RK3588) in
[Panorama](https://github.com/awesomefroggy29/Panorama), and confirmed or
added here. Both gave permission on 2026-11-22 to use their work in this
GPL-2.0 driver with credit. Nothing was copied; code their repository
inherits from `WoA-OpenMali/rk3588-GPU` was not used.

1. The paging node is a node of its own, a copy engine, below
   `NumExecutionNodes`. Naming the 3D node fails StartDevice; a node past
   the count makes a phantom node and a later 0xD1.
2. `BuildPagingBuffer` returns only `STATUS_SUCCESS` or
   `STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER`, otherwise bugcheck 0x10E.
   With no room for the marker it returns INSUFFICIENT_DMA_BUFFER before
   doing anything.
3. A GpuMmu driver's paging buffers arrive through `SubmitCommandVirtual`,
   which must not be a stub (0x119).
4. `PageTableAlignmentInBytes` is not 0 (0x7E).
5. `SchedulingCaps.MultiEngineAware` is checked for every WDDMv2 driver.
6. `PHYSICALADAPTERCAPS.DxgkPhysicalAdapterHandle` is dxgkrnl's
   `DeviceHandle` from StartDevice, not the driver's context.
7. QUERYSEGMENT4: the count pass is the one with `NbSegment` 0; the input's
   `PhysicalAdapterIndex` is 0. dxgkrnl 22631 passes the 26100 layout
   (0x28 bytes); QAI 15 is 0x14 bytes. Both are `C_ASSERT`s.
8. QAI 10 (HISTORYBUFFERPRECISION) is filled for every node.
9. At interface 0x5008 or later, `pfnCalibrateGpuClock` and
   `pfnSetStablePowerState` must be registered, or the start is refused
   with STATUS_INVALID_PARAMETER right after QAI 16.
10. At interface 0x4003 or later with test signing on, the primary clone
    path's rotation support needs Offset0 and no other offsets
    (0x113/0x1C otherwise).
11. `DxgkCbGetHandleData` returns NULL on a WDDMv2 adapter; use
    AcquireHandleData.
12. An allocation in a render's allocation list must be made resident
    first (section 16.10).
13. On an integrated adapter the local budget group must not be empty
    (section 16.11).

## 13. What the KMD expects of the UMD

### 13.1 Physical mode (today)

The UMD uses the same D3D10 DDI and physical-mode callbacks as at 1.3:
`pfnAllocateCb` with `MW_ALLOCATION_INFO` and the VA from
`MW_ESCAPE_ALLOC_INFO`, `pfnLockCb`, `pfnRenderCb` with `MW_COMMAND`s and
the allocation list, `pfnPresentCb`. It must not depend on the reported
version. The one 2.x addition is residency (16.10), turned on when
`MW_ESCAPE_WDDM` says `MW_WDDM_NEEDS_RESIDENCY`.

### 13.2 Virtual mode (P4 and P5, not implemented)

1. **Context:** `D3DKMTCreateContextVirtual` or `pfnCreateContextVirtualCb`,
   node 0, private data `MW_VCONTEXT_CREATE { Magic, AbiVersion }`.
2. **Allocations:** as today; the KMD reserves no VA and
   `MW_ESCAPE_ALLOC_INFO` returns `STATUS_NOT_SUPPORTED`.
3. **GPU VAs:** `pfnMapGpuVirtualAddressCb` or `D3DKMTMapGpuVirtualAddress`.
   Keep VAs in 32 MB to 4 GB (Panfrost's range); the hardware limit is
   2^35. Executable allocations must not cross a 16 MB boundary
   (`MK_EXEC_WINDOW`): reserve a 16 MB-aligned window and map them inside
   it. Wait for each map's paging fence before first use.
4. **Residency:** `pfnMakeResidentCb` after creating an allocation, wait on
   its paging fence; evict only on the runtime's trim or under budget.
5. **Submission:** `pfnSubmitCommandCb`/`D3DKMTSubmitCommand` with
   `Commands` = the GPU VA of a 4 KB per-context command allocation the KMD
   never reads. The work goes in private data:
   `MW_VSUBMIT { Magic, Count, MW_COMMAND[Count] }` (`MW_CMD_JOB`, `Slot` 0
   fragment or 1 vertex/tiler/compute, `Jc` the first job header's VA). No
   allocation or patch lists.
6. **Fences:** monitored fences (`pfnCreateSynchronizationObject2Cb`), a
   `pfnSignalSynchronizationObjectFromGpuCb` after each submit, CPU waits
   with `pfnWaitForSynchronizationObjectFromCpuCb`. Per-BO busy tracking
   replaces "wait for the device to go idle".
7. **CPU access:** `pfnLock2Cb`/`D3DKMTLock2`; the UMD waits on its own
   fences before reading GPU output.
8. **Primaries and shared surfaces:** created as today with
   `MW_ALLOC_PRIMARY`, kept in the aperture segment. Each process maps a
   shared allocation into its own VA space.
9. **Unchanged:** `MW_ESCAPE_GPU_INFO`, `MW_ESCAPE_STATS`, the other
   escapes, node 0.

## 15. The rules the host test checks

`make -C tests/wddm2-host run` (CI, Linux, ASan/UBSan) checks, for 1.3 and
2.x in both shapes and every budget setting:

- the paging node is a COPY node below `NumExecutionNodes`; the VPR paging
  node is a real node; one GpuMmu bit everywhere;
- `PageTableAlignmentInBytes` is not 0, VA bits = levels x index bits + 12,
  the internal VA is below 35 bits;
- the physical adapter handle is dxgkrnl's, and `(HANDLE)` of our context
  never comes back (source lint);
- one budget group; 1.3's plan is byte for byte the same whatever the 2.x
  knobs say, with no budget flag;
- the QUERYSEGMENT4 pass table, the 0x5008 power DDI rule, the rotation
  Offset0 rule;
- the fallback over every pattern of eight boots of four kinds (confirmed,
  no frame, TDR storm, cut): never more than two failed or three
  unconfirmed 2.0 boots in a row, never 2.0 again after a fallback with the
  same build, no fallback unless a limit was reached, the probe's one-shot,
  the stage steps and the confirm thresholds.

`make -C tests/vqueue-host run` (CI) runs the shape 1 job queue: Kick,
Reap, the AS bind, VirtualFault, SubmitCommandVirtual, the paging marker
and flush, CreateProcess/DestroyProcess and SetRootPageTable, copied
unchanged out of the driver by `extract.py`, on a simulated G52 with eight
address spaces. It checks the P3 gates of section 10.1 marked "host":
two processes at one VA on two ASes, LRU reuse of AS1-AS7, fault
containment, ordered rejection, slow and hung binds, FLUSH_TLB at paging
submit, quarantine, DestroyProcess, unverified PTE units, preemption and
resume on a bound AS, a full queue, copy-node holds and the three
resets that end them, completion after the end-of-chain clean. `make -C tests/vqueue-host identity
BASE=<rev>` checks shape 0 against another revision (section 10.1, G5).

## 16. Collecting evidence, and the failures found

### 16.1 Installing a package for a WDDM test

Stage the package without hot-installing it:
`pnputil /add-driver C:\mali\pkg\maliwddm.inf`. Then, as SYSTEM, set
`ConfigFlags |= 0x20` (CONFIGFLAG_REINSTALL) on
`HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7402\0`, wait until the value
has 0x20, and do a clean restart. For a baseline, `wddm-probe off`, reboot,
`wddm-probe check`: `WddmVersion 0x1300`, dxdiag WDDM 1.3.

### 16.2 Running a probe

1. `wddm-probe set 2000 phys uart`. If a serial logger is on UART0
   (1500000 8n1), start it before the reboot.
2. Clean restart.
3. If it hangs at the spinner, wait at least 3 minutes so the watchdog and
   the journal keep writing, then power off and on. The next boot is 1.3.
4. On whichever boot comes up, `wddm-probe check`, and keep
   `C:\mali\probe\` and the serial log.

What the output answers:

- **Accepted?** `WddmProbeConfirmed` against `WddmProbeFellBack`, the
  device status, and the DxgKrnl Admin log (event 549 names an
  adapter-start failure and its reason).
- **Where it stopped:** the journal (16.3 below for where it is). The last
  `> <DDI>` line without a matching `<`, any `watchdog ... still in` line,
  and the `QAI 15 ... handle` line.
- **The watchdog key** `Device Parameters\maliwddm\Probe<version>`, written
  every second for 5 minutes, then every 10 s or on change: `Wd_Seconds`,
  `Wd_Last` (last DDI entered), `Wd_Stuck`/`Wd_WorstStuck` (anything in
  progress over 2 s), `Cnt_<ddi>`, `Seq_<ddi>`, `Fails_<ddi>`,
  `LastFail_<ddi>`, `Pg_<op>`/`PgRefused_<op>` per paging operation,
  `QI_RefusedData1`, `AdapterLuidLow/High`, and in shape 1 `Wd_Processes`,
  `Wd_RootSets`, `Wd_PteWrites`, `Wd_VirtSubmits3d`. DDIs called above
  PASSIVE_LEVEL (CalibrateGpuClock, SubmitCommand, the ISR) appear only
  here.
- **The ETW capture:** `C:\mali\probe\etl-<time>\boot.etl.*`, one file per
  boot, flushed every second. Decode on Linux with
  `tools/etw/dxgk-decode.py` and an `events.json` made by
  `make-events-json.py` for the board's dxgkrnl.
- **If it came up:** dxdiag "Driver Model", `maliumd.dll` in `dwm.exe`, the
  `GPU Engine` counters by LUID (they exist at 1.3 too, so compare the
  LUID and whether 3D use moves), and Task Manager's Performance tab.

`ProbeUart 1` prints one watchdog line a second on UART0 (`ProbeUartBase`,
default 0x2AD40000). It needs neither the registry nor the file system.
Do not use it together with the kernel debugger on the same UART.

### 16.3 The boot journal, and reading it without Windows

`Services\maliwddm\Probe\Boot<n % 8>` (n = `Parameters\ProbeBoots`),
from DriverEntry on, only while 2.x is in effect:

- `E0001`, `E0002`, ...: `<ms since DriverEntry> <event>`. `> <DDI> #<call>
  seq <n>` is written and flushed before the DDI runs, `< <DDI> <status>`
  after it returns. QAIs 1, 10, 11, 13, 14, 15 and 16 are logged field by
  field. Also StartDevice's handle, CreateDevice and CreateContext flags,
  the first 64 BuildPagingBuffer operations, the first 8 unresolved
  OpenAllocation handles, RemoveDevice and the stop DDIs, the watchdog's
  "still in" lines, `confirmed`, and a once-a-second copy of the ISR, DPC
  and DMA-completed/preempted/vsync ring (first 32 of each).
- `Last` is the newest event, `Count` the number, `Probe\LastBootKey`
  names the newest boot's subkey.
- Limits: only at PASSIVE_LEVEL; the first 64 calls of each DDI plus every
  failure; 400 events on a default boot and none after the confirm, 1500
  on a probe. `ProbeJournalMax` can lower either, never above 1500.

If Windows does not come up at all, the journal is in the SYSTEM hive:

- **From TSPI-RESCUE** (the second Windows on the eMMC):

  ```
  reg load HKLM\OFF C:\Windows\System32\config\SYSTEM
  reg query HKLM\OFF\ControlSet001\Services\maliwddm\Probe /s
  ```

  with the main Windows' drive letter. To clear a probe from there:
  `reg add HKLM\OFF\ControlSet001\Services\maliwddm\Parameters /v WddmProbe
  /t REG_DWORD /d 0 /f`, then `reg unload HKLM\OFF`.

- **From Linux** (read only; do not write the hive from Linux):

  ```
  sudo mount -t ntfs3 -o ro,force /dev/mmcblk0pN /mnt/win
  mkdir ~/hive && cp /mnt/win/Windows/System32/config/SYSTEM{,.LOG1,.LOG2} ~/hive/
  sudo umount /mnt/win
  python3 -m venv ~/rv && ~/rv/bin/pip install regipy
  ~/rv/bin/regipy-process-transaction-logs ~/hive/SYSTEM -p ~/hive/SYSTEM.LOG1 \
      -s ~/hive/SYSTEM.LOG2 -o ~/hive/SYSTEM.clean
  hivexregedit --export ~/hive/SYSTEM.clean '\ControlSet001\Services\maliwddm\Probe'
  ```

  Replay the transaction logs: the newest flushed lines are in `SYSTEM.LOG1`
  and `LOG2`, and the main file lags. `hivexregedit` is in
  `libwin-hivex-perl`. `Select\Current` says whether the set is
  `ControlSet001`.

### 16.4 Back-out

- To 1.3 with the same package: `wddm-probe off`, clean restart.
- To an older package: find its `oem<N>.inf` with `pnputil /enum-drivers`
  (stage it again if gone), `pnputil /delete-driver oem<M>.inf` for the
  newer package without `/uninstall` (the higher-ranked package wins), then
  `ConfigFlags |= 0x20` as in 16.1 and a clean restart.
- `wddm-probe off` removes the boot-time capture. The `Services\maliwddm\Probe`
  key can be deleted once read.

### 16.6 Start refused after QAI 16, and the teardown bugcheck

Symptom: bugcheck 0x139 P1 3 (LIST_ENTRY corruption) a second after the
journal's last line, `< QueryAdapterInfo` for QAI 16.

Cause, read from dxgkrnl 10.0.22621.2428: at DDI interface 0x5008 or
later, `DXGADAPTER::Initialize` refuses an adapter without
`pfnCalibrateGpuClock` or `pfnSetStablePowerState`
(STATUS_INVALID_PARAMETER). The refusal led to
`StopDeviceAndReleasePostDisplayOwnership` and RemoveDevice, which freed
the adapter while the HPD and copy threads still waited on events inside
it: the 0x139 came from a timer on a freed wait block.

Fix: both DDIs registered at every 2.x interface; the stop DDI does all of
StopDevice's work, and RemoveDevice without a stop first stops the copy and
HPD threads and the backlight timer. `Wddm2PowerDdis` 0 reproduces the
refusal, which now ends in a clean stop, code 43 and Basic Display.

Tools: `tools/re/dxgk-annotate.py --winbindex dxgkrnl.sys <version>`
fetches a dxgkrnl build and its public symbols and disassembles it. To find
where a 0x113 subcode is raised, search its `dis.txt` for
`mov edx, 0x113` with `r8d` set to the subcode.

If a stack is needed, use the kernel debugger over UART0 with
`scripts/kd-listen.py` from edk2-rk3576, which saves the register context
and 48 KB of stack on a fatal error:

1. On the host, keep one reader on the debug probe:
   `scripts/kd-resilient.sh <raw-file> <log-file>` (1500000 baud), then
   stop the console logger.
2. On the board: `bcdedit /dbgsettings serial debugport:1 baudrate:1500000`,
   `bcdedit /debug on`. UART0 (`0x2AD40000`) is the DBG2 port.
3. Set the probe without `uart`.
4. Restart with the listener already running; without it the boot crawls.
5. Afterwards `bcdedit /debug off`. Copy `dxgkrnl.sys`, `dxgmms2.sys` and
   `ntoskrnl.exe` and name the return addresses with
   `tools/re/dxgk-annotate.py <dir> --local <file>`.

KD changes boot timing; on the CM5-IO it starved USB enumeration.

### 16.7 Bugcheck 0x113, subcode 0x1C

Raised in `DMMVIDPNPRESENTPATH::SetRotationSupport` when the driver
supports path-independent rotation (interface 0x4003 or later) and test
signing is on. The primary clone path needs Offset0 and no Offset90, 180 or
270 (P3 1 or 2 if broken); any other path needs at least one Offset bit
(P3 0). P2 is the bits reported. Fixed by adding Offset0 (0x1F);
`Wddm2RotOffset` 0 reproduces it.

### 16.8 Black screen: presents skipped, UMD on softpipe

Symptom at 2.0: `Escape(ALLOC_INFO): 0xc0000008`, Panfrost fails
`CREATE_BO`, every UMD runs on softpipe, presents counted as skipped.
Cause: `DxgkCbGetHandleData` returns NULL on a WDDMv2 adapter. Fixed with
AcquireHandleData; `Wddm2AcquireHandle` 0 reproduces it.

### 16.9 D3DKMTRender fails with 0xc0000001

Symptom: HDMI has a signal, `renders 0`, no `Cnt_Render`, m5test's render
fails in D3DKMTRender with 0xc0000001, the UMDs fall back to CPU paths.
`m5test renderprobe` runs D3DKMTRender calls that change one thing each
without a reboot:

| | variant |
|---|---|
| A | node 0, one allocation, locked before |
| B | node 0, no allocation list |
| C | one allocation, not locked before |
| D | one allocation, NullRendering |
| E | no allocations, one command the driver refuses (0xc000000d means DxgkDdiRender was reached) |
| F | node 1, the copy node |
| G | one allocation, a command the driver refuses (0xc0000001 expected at 2.0) |
| H | the same, made resident first (0xc000000d expected) |

A to D and F have no command, so dxgkrnl completes them without calling the
driver. Cause: section 16.10.

### 16.10 Residency, the 2.x rule

dxgmms2's `VIDMM_GLOBAL::ReferenceDmaBuffer` refuses a DMA buffer with a
command whose allocation list names an allocation that was not requested to
be resident ("Failed to reference DMA buffer: Allocation is not requested to
be resident", 0xc0000001), unless it is pinned or the adapter is in IoMmu
mode. WDDM 1.x paged in whatever the list named; 2.x needs MakeResident on
the rendering device first.

The fix (`win32-compat/malikm_drm.c`): when the KMD reports
`MW_WDDM_NEEDS_RESIDENCY`, every buffer the shim creates or opens is made
resident on the current device through the runtime's
`pfnCreatePagingQueueCb`/`pfnMakeResidentCb`, or the D3DKMT calls when not
bound to a runtime device. One paging queue per device, the paging fence is
waited for on the CPU, nothing is evicted. The UMD log
(`C:\mali\log\<process>-*.txt`; `mkdir C:\mali\log`, stop with
`echo > C:\mali\log\off`) has `residency: ...` lines: whether the escape
saw 2.x, the paging queue, and any MakeResident that failed. Plain `m5test`
prints `MakeResident: 0x00000000` and `PASS: the Mali ran a job submitted
through WDDM`.

### 16.11 Bugcheck 0x7E, divide by zero in dxgmms2

Symptom: GPU work runs at 2.0, then 0x7E with P1 0xC0000094 in dxgmms2 at
`VIDMM_COMMIT_TELEMETRY::LogMemoryState+0x160`. That function divides usage
by the local segment group's budget, and on an integrated adapter only the
local group. With the segment in the non-local budget group the local
budget was 0. It is reached from paging telemetry (long paging packet,
defrag pass, commit failures), so short boots do not hit it.

Fix: at 2.x the segment is in the local budget group (flags 0x88005). The
journal's plan line shows `local 1 (flags 0x88005)`. `Wddm2LocalBudget` 0
reproduces the bugcheck; `Wddm2Budget` 0 drops both groups. If VidMm ever
refuses an aperture in the local group, the next step is a second, memory
segment with `PopulatedFromSystemMemory` in the local group, as Intel and
AMD integrated drivers do.

### 16.12 The first 2.0 desktop: what was seen

2026-11-24, TaishanPi 3M, HDMI 2560x1440: LogonUI and the desktop,
`renders` above 12000 at 88 s, `m5test` PASS, Task Manager shows the GPU
with 1.0 GB, dxdiag Driver Model WDDM 2.0, feature levels 10_1 to 9_1. The
same package at 1.3 also boots. A 15 s window drag (n=1 per mode, not a
result): total CPU about 20% at 2.0 against 26% at 1.3. In both modes dwm
does thousands of GPU copies of about 1 ms each, a UMD cost.

Not yet tested at 2.0: a drag with n of at least 3 per mode, a long
session, suspend and resume, HDMI hot-plug, a forced TDR, 10 cold boots.

### 16.13 Checking the default, and going back to 1.3

On a board with no values set:

1. `wddm-probe default`, reboot. The desktop, dxdiag WDDM 2.0,
   `Device Parameters\maliwddm\WddmVersion` 0x2000, `WddmProbeResult` 1.
2. About 20 s after the desktop: `Parameters\WddmProbeConfirmed` 0x2000,
   `WddmProbeArmed` 0. `m5test wddm` prints the stage, the counts, the
   class of the last miss, and any fallback with its build, boot and
   reason.
3. `maliwddm-counters check`: `\RK3576 GPU(gpu0)\WDDM version` 20 (13 at
   1.3) and `WDDM fallback reason` 0.
4. `wddm-probe off`, reboot: WDDM 1.3 and the desktop.

At 0x1300 the driver is the 1.3 driver: one node, segment flags 0x5, the
1.3 DDI table, no arming, no journal, and no watchdog unless
`ProbeWatchdog` 1.

### 16.14 Telling a failure from a power cut

The fallback rules are in section 2. To check them on a board:

1. Install the package. `m5test wddm`: stage 3 or more within 20 s of the
   desktop, armed 0 and confirmed 0x2000 after about 20 s.
2. Cut the power at the desktop within 20 s of LogonUI and boot again: 2.0,
   `m5test wddm` shows one cut and the last miss "frames, then no
   confirm". Boot normally: the counts return to 0.
3. `maliwddm-counters check`: `WDDM version` 20, `WDDM fallback reason` 0.

Fixed on 2026-11-27: with DXGI redirection, a flip model swap chain froze
the session at 2.0 ([EDGE-PRESENT.md](EDGE-PRESENT.md), "The WDDM 2.0
session hang"). Every process gets redirection at 2.x now (`UmdRedirect`).
