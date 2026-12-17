# The shape 1 (GpuMmu) job queue on the host: the production Kick/Reap,
# AS bind, fault, paging-flush and process DDIs of command.c, wddm2x.c and
# maligpu.c, copied out by extract.py, against a simulated G52 with eight
# address spaces. `make run`.
#
# `make identity BASE=<rev>` also builds the same physical-mode (shape 0)
# run from the sources of <rev> and checks that both write the same GPU
# registers and send dxgkrnl the same notifications, in the same order.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
          -Wno-multichar -Wno-unused-function -Wno-sign-compare -Wno-error=incompatible-pointer-types -Wno-incompatible-pointer-types -I../malikm-host/mock -I. -I../../include -pthread

GPU  = Poll,?VirtualAsCommand,?VirtualAsFlush,?MkAsFlush,?MkAsIdle,?VirtualAsSetRoot,?MkAsProgram,?MkAsProgramStep,\
?VirtualAsFaultMask,?MkAsMaskFault,?MkAsUnmaskFault,?MkAsTakeFault,?MkJobWaitIdle,MkJobStart,?MkJobStartAs,\
MkJobTakeStatus,MkJobSlotStatus,MkJobHardStop,MkJobSoftStop,MkJobHead,MkJobTail,MkIsr,?MkIsrAs
CMD  = @MW_SYNC,SecondSub,MwCreateDevice,MwCreateContext,NotifyCompleted,FenceBefore,FinishPreempt,\
MarkStarted,PromoteOv,?OvSameAs,KickOverlap,?VirtualFault,AbortOv,?MwAbortVirtualRunning,?MwCancelVirtualBind,?AcquireVirtualAs,Kick,MaybeStop,\
AbortHead,FaultReset,ReapHead,ReapOv,Reap,MwJobInterrupt,SyncSubmit,SyncPoll,Synchronize,\
MwSubmitCommand,?MwQueueVirtual,@MW_PREEMPT,SyncPreempt,?SyncReset,?@MW_COPY_RESET,?SyncCopyReset
W2X  = ?@MW_PROCESS,@MW_COPY_DONE,SyncCopyDone,?CopyHold,?MwCopyHoldAfterReset,?MwCopyHoldAbort,?SyncCopySubmit,MwCopyNodeSubmit,MwCreateProcess,?@MW_AS_DESTROY,?SyncDestroyAddressSpace,\
MwDestroyProcess,MwSetRootPageTable,?@MW_PAGING_SUBMIT,?FlushPagingAs,?SyncVirtualPaging,MwSubmitCommandVirtual,\
?MwBuildVirtualPagingMarker
TYPES = ?@MW_PROCESS,@MW_DEVICE,@MW_CONTEXT,@MW_PRESENT_OP,@MW_DMA_PRIVATE,@MW_SUBMISSION,@MW_SUB_REC

empty :=
space := $(empty) $(empty)
list = $(subst $(space),,$(1))

define generate
	mkdir -p $(2)
	python3 extract.py $(2)/types.gen.h $(1)/drivers/maliwddm/maliwddm.h:$(call list,$(TYPES))
	python3 extract.py $(2)/driver.gen.c $(1)/drivers/common/maligpu.c:$(call list,$(GPU)) \
	    $(1)/drivers/maliwddm/command.c:$(call list,$(CMD)) $(1)/drivers/maliwddm/wddm2x.c:$(call list,$(W2X))
endef

SOURCES = ../../drivers/common/maligpu.c ../../drivers/maliwddm/command.c ../../drivers/maliwddm/wddm2x.c \
          ../../drivers/maliwddm/maliwddm.h ../../drivers/maliwddm/gpummu.h ../../drivers/maliwddm/slots_calc.h

vqueue-host: test.c sim.c sim.h prelude.h extract.py $(SOURCES)
	$(call generate,../..,gen)
	$(CC) $(CFLAGS) -Igen -o $@ test.c sim.c ../malikm-host/mock.c

run: vqueue-host
	ASAN_OPTIONS=detect_leaks=0 ./vqueue-host

identity: vqueue-host
	@test -n "$(BASE)" || { echo "identity: BASE=<rev> is required"; exit 1; }
	rm -rf base && mkdir -p base/tree
	git -C ../.. archive $(BASE) drivers include | tar -x -C base/tree
	$(call generate,base/tree,base)
	$(CC) $(CFLAGS) -DBASELINE -Ibase -o base/vqueue-host test.c sim.c ../malikm-host/mock.c
	ASAN_OPTIONS=detect_leaks=0 ./vqueue-host trace > base/now.txt
	ASAN_OPTIONS=detect_leaks=0 base/vqueue-host trace > base/base.txt
	diff -u base/base.txt base/now.txt && echo "identity: shape 0 matches $(BASE) ($$(wc -l < base/now.txt) events)"

clean:
	rm -rf vqueue-host gen base
