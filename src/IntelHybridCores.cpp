//  IntelHybridCores: P-core / E-core awareness for macOS on Intel hybrid CPUs (Alder Lake, Raptor Lake).
//  Copyright (c) 2026 Rodrigo Lacerda Rangel Santos. MIT License (see LICENSE).
//
//  The Intel build of XNU never shipped on a hybrid Mac, so it treats every CPU of an Alder/Raptor Lake chip as equal.
//  It already contains, unused, most of what Apple Silicon uses to tell cores apart; this Lilu plugin fills it in:
//
//  1. Scheduling by QoS (like Apple Silicon / Linux ITMT). choose_processor_smt (sched_prim.c) already honours two
//     per-pset masks that only the ARM performance controller writes (zero on Intel):
//       perfcontrol_cpu_preferred_bitmask  idle CPUs in this mask are tried first
//       perfcontrol_cpu_migration_bitmask  CPUs to avoid (including the thread's last-CPU hint)
//     The hook fills both from the thread's effective QoS, calls the original and clears them (pset lock is held).
//     Strict mode (4) also hooks the dualq scheduler's choose_thread (a P-core does not take a background thread from
//     the shared run queue: returns THREAD_NULL with must_idle, the exit the kernel itself uses for NO_SMT threads) and
//     thread_avoid_processor (a background thread running on a P-core is moved off).
//  2. hw.nperflevels = 2 and hw.perflevel0/1.* ("Performance" / "Efficiency"). kern_mib.c registers both nodes, but LTO
//     folded the single-type x86 machine functions into sysctl_hw_generic, so the oid_handler of those nodes is replaced
//     (the nodes live in __DATA_CONST: written with Lilu's kernel write enabled).
//  3. Activity Monitor labels (CPU History: "Core N - Performance/Efficiency"): it reads IODeviceTree "cpus" children
//     "cluster-type" ("P"/"E") and "logical-cpu-id", sorting all children by the id. The children here are the ACPI
//     processors (unit address = x2APIC id); unused ACPI processors get ids 64+ so they sort last.
//
//  Modes (boot-arg hcmode=N, default 2; sysctl debug.hc_mode at runtime):
//    0 off   1 background/maintenance prefer E   2 = 1 + everything else prefers P (background on a P-core moves to an
//    idle E-core)   3 = 2 + utility prefers E   4 = 3 + background STRICTLY on E (as on Apple Silicon)
//  Real-time threads are never touched. A background thread promoted above priority 20 (holding a lock someone waits
//  for) escapes strict mode to avoid priority inversion.
//
//  SMT awareness (P-cores with HyperThreading): when choosing a CPU for foreground work, P-core secondaries whose
//  sibling is busy are deprioritized (added to the migration mask). This avoids placing two foreground threads on the
//  same physical P-core (sharing execution resources via HT), similar to Linux ITMT's per-core priority ranking.
//  Stats: smt prim = foreground→P-primary, sec-free = →P-secondary (sibling idle), sec-cont = →P-secondary (contended).
//
//  Boot-args: -hcoff (plugin off), -hcschedoff (no scheduler hooks), -hcperfoff (no hw.perflevel / labels),
//  -hcsmtoff (no SMT-aware foreground scheduling on P-cores with HyperThreading).
//  hchwp=P,E (0..255): set the HWP energy-performance preference per core type (P, E). Off by default; the
//  hint is written only where HWP is already enabled, and -hchwpenable enables HWP itself (R/W1-Once, so it
//  stays until the next reset). debug.hc_hwp reports what each CPU accepted.
//  hcprofile=N (0 normal, 1 boost, 2 safeguard) applies HWP min/max/EPP, PL1/PL2 and EE-turbo as one
//  profile; hcthermal=hot,cool adds the thermal hysteresis. debug.hc_profile switches at runtime,
//  debug.hc_profrep and debug.hc_telemetry report what was applied and what the package is doing.
//  hcpower=bat,ac (e.g. hcpower=4,2): auto-switch mode by power source (battery→4, AC→2).
//  sysctl: debug.hc_mode, debug.hc_stat, debug.hc_perf (0 off, 1 all, 2 not machdep.cpu totals, 3 not hw.physicalcpu; boot-arg hcperf=N), debug.hc_smt (1/0),
//  debug.hc_power ("bat,ac" to enable, "0" to disable), debug.hc_log.
//
//  Every kernel offset below comes from xnu-12377 and was checked on macOS 26.7.2 (25G332) and 26.7.3 (25G342). Each hook is installed only
//  if the instructions that use those offsets are found byte for byte; otherwise that part stays off (see debug.hc_log).
//  Requires E-cores to be SMT primaries: with CpuTopologyRebuild's default mode (E-cores reported as SMT siblings of the
//  P-cores) the scheduler part disables itself.
#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>
#include <Headers/kern_version.hpp>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IONotifier.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOMessage.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <sys/sysctl.h>
#include <i386/proc_reg.h>   // rdmsr64 / wrmsr64

// ---- log: last lines kept for sysctl debug.hc_log (IOLog of injected kexts often never reaches `log show`)
static char gLog[1536];
static void hcLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void hcLog(const char *fmt, ...) {
	char line[200];
	va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof(line), fmt, ap); va_end(ap);
	SYSLOG("hc", "%s", line);
	size_t used = strlen(gLog), add = strlen(line) + 1;
	if (used + add >= sizeof(gLog)) { gLog[0] = 0; used = 0; }
	strlcat(gLog, line, sizeof(gLog)); strlcat(gLog, "\n", sizeof(gLog));
}

// ---- kernel layout: table verified on macOS 26.7.2 (25G332) and 26.7.3 (25G342). The scheduler
// entries (pref/mig/sched_pri/primary) are replaced at load by resolveChooseOffsets() when that table
// no longer matches the kernel (or when -hcresolve forces it); without a successful resolution the
// hook is not installed at all (state 7). The remaining entries are only byte-checked where the
// strict-mode block below uses them.
static uint32_t kPrefOff = 0x8a0, kMigOff = 0x8a8;            // pset: preferred / migration bitmask
static uint32_t kSchedPriOff = 0x434, kThBoundProc = 0x4b0;   // thread: sched_pri, bound_processor
static uint32_t kProcState = 0x00, kProcPset = 0x28, kProcCurPri = 0x30, kCpuIdOff = 0x48, kProcMustIdle = 0x71;
static uint32_t kProcBoundRq = 0x268, kProcPrimary = 0x618;   // processor: bound run queue, processor_primary
static uint32_t kPsetMainRq = 0x110, kRqHighq = 0x00, kRqCount = 0x18, kRqQueues = 0x20;   // run_queue
static bool gOffResolved = false;   // the four scheduler offsets came from signatures, not the table
static constexpr int kQosPolicy = 0x35;     // TASK_POLICY_QOS (policy_internal.h)
static constexpr int kRtPri = 97;           // BASEPRI_RTQUEUES
static constexpr int kStrictMaxPri = 20;    // background/maintenance base priority is 4; above 20 = promoted

static mach_vm_address_t gChOrg = 0, gCtOrg = 0, gAvOrg = 0;
static int (*gQos)(void *thread, int flavor) = nullptr;
static void **gProcArray = nullptr;
static int (*gCpuNumber)() = nullptr;
static volatile int gMode = 2;

// ---- 1.5 starvation guard: in mode 4 a background thread that holds a lock a foreground thread waits
// for can be kept off the P cores while that foreground thread spins. Count strict actions inside a
// 100 ms window; above -hcboost=<n> per window, stop being strict until the window ends (the documented
// mode-3 fallback), then resume. Off unless the boot argument is given, so the default is unchanged.
extern "C" uint64_t mach_absolute_time(void);
extern "C" void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
static uint32_t gBoostThresh = 0;
static volatile uint64_t gBoostEnd = 0;    // ns, end of the current window
static volatile uint32_t gBoostHits = 0;   // strict actions taken inside the window
static inline uint64_t hcNowNs() { uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns; }
static inline bool boostRelaxed(uint64_t now) { return gBoostThresh && now < gBoostEnd && gBoostHits > gBoostThresh; }
static inline void boostCount(uint64_t now) {
	if (now >= gBoostEnd) { gBoostEnd = now + 100000000ULL; gBoostHits = 0; }
	__sync_fetch_and_add(&gBoostHits, 1);
}
static uint64_t gPMask = 0, gEMask = 0;
static uint32_t gState = 0;     // 1 ok, 2 symbols, 3 kernel layout differs, 4 not hybrid / CPU types, 5 route, 6 E not primary, 7 offsets unresolved
static bool gStrictOk = false;
// Diagnostics counters. The scheduler path must not take a shared locked cache line, so every CPU writes only its
// own row (the hooks run with preemption disabled) and the sysctl sums the rows on read. Exactness is not needed.
static uint64_t gStC[64][10] {};   // bg E/P, fg P/E, utility E/P, strict: refused/moved/swapped, boost relaxed
static uint64_t gSmtC[64][3] {};   // fg: P-prim, P-sec (free sibling), P-sec (contended)
static inline int hcThisCpu() { const int n = gCpuNumber ? gCpuNumber() : -1; return n >= 0 && n < 64 ? n : 0; }
static inline void hcBump(int i) { gStC[hcThisCpu()][i]++; }
static inline void hcBumpSmt(int i) { gSmtC[hcThisCpu()][i]++; }
static uint64_t hcStSum(int i) { uint64_t v = 0; for (int c = 0; c < 64; c++) v += gStC[c][i]; return v; }
static uint64_t hcSmtSum(int i) { uint64_t v = 0; for (int c = 0; c < 64; c++) v += gSmtC[c][i]; return v; }
static volatile int gTput = 0;     // throughput placement (upstream 0.3.0): P primaries, then E, then P HT siblings
static uint64_t gPPrimMask = 0, gPSecMask = 0;
static uint8_t gSib[64] {};      // HT sibling (same CPUID core id) of each P-secondary
static bool gSmtAware = false;
static volatile int gSmtOn = 1;

// ---- power source auto-mode: batMode on battery, acMode on AC (IOPMPowerSource notification)
static volatile int gBatMode = 4, gAcMode = 2;
static bool gPowerAuto = false;
static IONotifier *gPwrNotifier = nullptr;

// ---- per-CPU probe (CPUID on every CPU, interrupts off)
static uint8_t gCoreType[64] {};
static uint32_t gApic[64] {}, gCoreId[64] {}, gL2Id[64] {}, gCache[64][4] {};   // L1i, L1d, L2, L3 bytes
static inline void cpuidx(uint32_t l, uint32_t s, uint32_t &a, uint32_t &b, uint32_t &c, uint32_t &d) {
	asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(l), "c"(s));
}
static uint32_t shiftFor(uint32_t n) { uint32_t s = 0; while ((1u << s) < n) s++; return s; }
static void hcProbe(void *) {
	const int n = gCpuNumber();
	if (n < 0 || n >= 64) return;
	uint32_t a, b, c, d;
	cpuidx(0x1a, 0, a, b, c, d);
	gCoreType[n] = (uint8_t)(a >> 24);            // 0x40 Core (P), 0x20 Atom (E)
	cpuidx(0xb, 0, a, b, c, d);
	gApic[n] = d; gCoreId[n] = d >> (a & 0x1f);   // x2APIC, physical core id
	for (uint32_t i = 0; i < 8; i++) {
		cpuidx(4, i, a, b, c, d);
		const uint32_t type = a & 0x1f, level = (a >> 5) & 7;
		if (!type) break;
		const uint32_t size = ((b >> 22) + 1) * (((b >> 12) & 0x3ff) + 1) * ((b & 0xfff) + 1) * (c + 1);
		if (level == 1) gCache[n][type == 2 ? 0 : 1] = size;
		else if (level == 2) { gCache[n][2] = size; gL2Id[n] = gApic[n] >> shiftFor(((a >> 14) & 0xfff) + 1); }
		else if (level == 3) gCache[n][3] = size;
	}
}

template <typename T> static inline T fld(void *p, uint32_t off) { return *reinterpret_cast<volatile T *>((uint8_t *)p + off); }
static inline bool isPCpu(void *proc) { const uint32_t id = fld<uint32_t>(proc, kCpuIdOff); return id < 64 && ((gPMask >> id) & 1); }

// thread class in the current mode: 1 wants E, 2 wants P, 0 no rule
static inline int hcClass(int qos, int mode) {
	switch (qos) {
	case 1: case 2: return 1;                                     // MAINTENANCE, BACKGROUND
	case 3: return mode >= 3 ? 1 : 0;                             // UTILITY
	case 0: case 4: case 5: case 6: return mode >= 2 ? 2 : 0;     // unspecified, LEGACY, USER_INITIATED, USER_INTERACTIVE
	default: return 0;
	}
}
static inline bool strictBg(void *th) {
	if (fld<int16_t>(th, kSchedPriOff) >= kStrictMaxPri) return false;
	const int q = gQos(th, kQosPolicy);
	return q == 1 || q == 2;
}
static void *bestECpu() {   // idle E-core first, else the one running the lowest priority
	void *best = nullptr; int bestPri = 1 << 30;
	for (uint64_t m = gEMask; m; m &= m - 1) {
		void *p = gProcArray[__builtin_ctzll(m)];
		if (!p) continue;
		const int st = fld<int>(p, kProcState);
		if (st == 4) return p;                 // PROCESSOR_IDLE
		if (st != 5 && st != 6) continue;      // DISPATCHING, RUNNING
		const int pri = fld<int>(p, kProcCurPri);
		if (pri < bestPri) { bestPri = pri; best = p; }
	}
	return best;
}

// ---- occupancy sampler (upstream 0.3.1): the choice counters count decisions, not time. Writing N > 0 to
// debug.hc_stat zeroes every counter and then samples each CPU's state every 10 ms for N seconds, so hc_stat also
// reports how many cores were busy on average. No sampling and no timer unless the sysctl asks for it.
static thread_call_t gOccTc = nullptr;
static volatile uint64_t gOccEnd = 0;   // mach_absolute_time deadline, 0 = off
static uint64_t gOcc[5] {};             // samples, busy P cores, P cores with both HT threads busy, busy E cores, idle E while an HT pair runs
static void occSample() {
	const int self = gCpuNumber();
	auto busy = [self](uint32_t i) {
		void *p = gProcArray[i];
		if (!p || (int)i == self) return false;
		const int st = fld<int>(p, kProcState);
		return st == 5 || st == 6;   // DISPATCHING, RUNNING
	};
	uint64_t pBusy = 0, pBoth = 0, eBusy = 0, eIdle = 0;
	const uint64_t phys = gSmtAware ? gPPrimMask : gPMask;
	for (uint64_t m = phys; m; m &= m - 1) {
		const uint32_t i = (uint32_t)__builtin_ctzll(m);
		const bool b0 = busy(i);
		bool b1 = false;
		if (gSmtAware)
			for (uint64_t s = gPSecMask; s; s &= s - 1) {
				const uint32_t j = (uint32_t)__builtin_ctzll(s);
				if (gSib[j] == i) { b1 = busy(j); break; }
			}
		if (b0 || b1) pBusy++;
		if (b0 && b1) pBoth++;
	}
	for (uint64_t m = gEMask; m; m &= m - 1) {
		const uint32_t i = (uint32_t)__builtin_ctzll(m);
		if (busy(i)) eBusy++;
		else if ((int)i != self) eIdle++;
	}
	gOcc[0]++; gOcc[1] += pBusy; gOcc[2] += pBoth; gOcc[3] += eBusy;
	if (eIdle && pBoth) gOcc[4]++;
}
static void occTick(thread_call_param_t, thread_call_param_t) {
	const uint64_t end = gOccEnd;
	if (!end || mach_absolute_time() >= end) { gOccEnd = 0; return; }
	occSample();
	uint64_t dl; clock_interval_to_deadline(10, kMillisecondScale, &dl); thread_call_enter_delayed(gOccTc, dl);
}

// ---- 3. HWP energy-performance preference per core type (opt-in: hchwp=P,E; no write by default).
// The hint only exists where the hardware already runs HWP: IA32_PM_ENABLE (0x770) is R/W1-Once and is 0 at
// power-on, and every other HWP MSR raises #GP until HWP_ENABLE is set, so each CPU is checked for
// CPUID.06H:EAX[7] (HWP present), [10] (the EPP field exists) and IA32_PM_ENABLE[0] before any access.
// Only IA32_HWP_REQUEST[31:24] is changed: min/max/desired and the activity window keep the values the
// platform programmed. -hchwpenable sets HWP_ENABLE itself, which cannot be undone before the next reset.
static constexpr uint32_t kMsrPmEnable = 0x770, kMsrHwpRequest = 0x774;
static constexpr uint32_t kMsrHwpCaps = 0x771, kMsrPkgPowerUnit = 0x606, kMsrPkgPowerLimit = 0x610, kMsrPowerCtl = 0x1fc;
static volatile uint32_t gHwpEppP = 0xffffffff, gHwpEppE = 0xffffffff;   // 0xffffffff = not requested
static bool gHwpEnable = false;       // -hchwpenable: write IA32_PM_ENABLE[HWP_ENABLE] first
static uint8_t gHwpEppBefore[64] {}, gHwpEppAfter[64] {};
static uint32_t gHwpApplied = 0, gHwpFailed = 0, gHwpNotEnabled = 0, gHwpNoHwp = 0, gHwpNoEpp = 0, gHwpBadType = 0;
static char gHwpRep[200] = "off";
static void hcHwpApply(void *) {
	const int n = gCpuNumber();
	if (n < 0 || n >= 64) return;
	const uint8_t type = gCoreType[n];
	if (type != 0x40 && type != 0x20) { __sync_fetch_and_add(&gHwpBadType, 1); return; }   // unclassified CPU: never write
	uint32_t a, b, c, d;
	cpuidx(6, 0, a, b, c, d);
	if (!((a >> 7) & 1)) { __sync_fetch_and_add(&gHwpNoHwp, 1); return; }
	if (!((a >> 10) & 1)) { __sync_fetch_and_add(&gHwpNoEpp, 1); return; }
	if (gHwpEnable) wrmsr64(kMsrPmEnable, rdmsr64(kMsrPmEnable) | 1ULL);
	if (!(rdmsr64(kMsrPmEnable) & 1)) { __sync_fetch_and_add(&gHwpNotEnabled, 1); return; }
	const uint64_t req = rdmsr64(kMsrHwpRequest);
	const uint32_t epp = (type == 0x20 ? gHwpEppE : gHwpEppP) & 0xff;
	gHwpEppBefore[n] = (uint8_t)(req >> 24);
	const uint64_t want = (req & ~0xff000000ULL) | ((uint64_t)epp << 24);
	if (want != req) wrmsr64(kMsrHwpRequest, want);
	const uint32_t got = (uint32_t)((rdmsr64(kMsrHwpRequest) >> 24) & 0xff);   // read back: the only proof it took
	gHwpEppAfter[n] = (uint8_t)got;
	if (got == epp) __sync_fetch_and_add(&gHwpApplied, 1);
	else __sync_fetch_and_add(&gHwpFailed, 1);
}

// ---- hooks
static void *chHook(void *pset, void *processor, void *thread, void *options) {   // choose_processor_smt
	if (!pset || !processor || !thread) return FunctionCast(chHook, gChOrg)(pset, processor, thread, options);
	const int mode = gMode;
	if (mode <= 0 || fld<int16_t>(thread, kSchedPriOff) >= kRtPri) return FunctionCast(chHook, gChOrg)(pset, processor, thread, options);
	const int qos = gQos(thread, kQosPolicy), cls = hcClass(qos, mode);
	if (!cls) return FunctionCast(chHook, gChOrg)(pset, processor, thread, options);
	auto pref = reinterpret_cast<volatile uint64_t *>((uint8_t *)pset + kPrefOff);
	auto mig = reinterpret_cast<volatile uint64_t *>((uint8_t *)pset + kMigOff);
	if (cls == 1) {
		*pref = gEMask;
		*mig = gPMask;
	} else if (gTput && gSmtAware && gSmtOn) {
		// throughput (upstream 0.3.0): P primaries first, then E cores (in neither mask), only then P HT siblings
		*pref = gPPrimMask;
		*mig = gPSecMask;
	} else if (gSmtAware && gSmtOn) {
		// SMT-aware foreground: prefer all P, avoid E + P-secondaries whose sibling is busy (contended HT)
		uint64_t avoid = gEMask;
		for (uint64_t m = gPSecMask; m; m &= m - 1) {
			const uint32_t s = (uint32_t)__builtin_ctzll(m);
			void *sp = gProcArray[s];
			if (!sp) continue;
			void *pr = gProcArray[gSib[s]];
			if (pr && fld<int>(pr, kProcState) >= 5) avoid |= 1ULL << s;   // sibling dispatching/running
		}
		*pref = gPMask & ~avoid;   // contended P-secondaries leave the preferred set too
		*mig = avoid;
	} else {
		*pref = gPMask;
		*mig = gEMask;
	}
	void *r = FunctionCast(chHook, gChOrg)(pset, processor, thread, options);
	*pref = 0; *mig = 0;
	if (r && mode >= 4 && gStrictOk && cls == 1 && qos != 3 && isPCpu(r) && strictBg(thread)) {
		// Only refusals and avoids count towards the threshold: choose_thread runs for every decision, so
		// counting it here saturated the window instantly and left mode 4 permanently relaxed.
		const bool relax = gBoostThresh && boostRelaxed(hcNowNs());
		if (!relax) if (void *e = bestECpu()) { r = e; hcBump(8); }
	}
	if (r) {
		const uint32_t id = fld<uint32_t>(r, kCpuIdOff);
		const bool isE = id < 64 && ((gEMask >> id) & 1);
		hcBump((cls == 2 ? 2 : qos == 3 ? 4 : 0) + (cls == 2 ? isE : !isE));
		if (cls == 2 && gSmtAware && gSmtOn && !isE && id < 64) {
			if ((gPPrimMask >> id) & 1) hcBumpSmt(0);
			else {
				void *pr = gProcArray[gSib[id]];
				hcBumpSmt(pr && fld<int>(pr, kProcState) >= 5 ? 2 : 1);
			}
		}
	}
	return r;
}
// sched_dualq_choose_thread(processor, priority): thread_select passes only rdi/esi (the original ignores the rest)
static void *ctHook(void *processor, int priority, void *prev, int reason) {
	if (!processor) return FunctionCast(ctHook, gCtOrg)(processor, priority, prev, reason);
	if (gMode >= 4 && isPCpu(processor) && fld<int>(processor, kProcBoundRq + kRqCount) == 0) {
		uint8_t *rq = fld<uint8_t *>(processor, kProcPset) + kPsetMainRq;
		const int hq = fld<int>(rq, kRqHighq);
		if (fld<int>(rq, kRqCount) > 0 && hq >= priority && hq >= 0 && hq < 128) {
			void *head = fld<void *>(rq, kRqQueues + (uint32_t)hq * 8);   // runq_links is the first field of a thread
			if (head && strictBg(head)) {
				if (gBoostThresh) {
					const uint64_t now = hcNowNs();
					if (boostRelaxed(now)) {
						hcBump(9);
						return FunctionCast(ctHook, gCtOrg)(processor, priority, prev, reason);
					}
					boostCount(now);
				}
				*reinterpret_cast<volatile bool *>((uint8_t *)processor + kProcMustIdle) = true;   // or thread_select spins
				hcBump(6);
				return nullptr;
			}
		}
	}
	return FunctionCast(ctHook, gCtOrg)(processor, priority, prev, reason);
}
static bool avHook(void *processor, void *thread, int reason) {   // sched_dualq_thread_avoid_processor
	if (!processor || !thread) return false;
	if (FunctionCast(avHook, gAvOrg)(processor, thread, reason)) return true;
	if (gMode < 2 || !isPCpu(processor) || fld<void *>(thread, kThBoundProc) == processor || !strictBg(thread)) return false;
	if (gMode >= 4) {
		if (gBoostThresh) {
			const uint64_t now = hcNowNs();
			if (boostRelaxed(now)) { hcBump(9); return false; }
			boostCount(now);
		}
		hcBump(7); return true;
	}
	for (uint64_t m = gEMask; m; m &= m - 1) {   // modes 2/3: only when an E-core is idle
		void *e = gProcArray[__builtin_ctzll(m)];
		if (e && fld<int>(e, kProcState) == 4) { hcBump(7); return true; }
	}
	return false;
}

// Strict-mode offsets, same philosophy as the scheduler set: signatures with wildcard displacements,
// unique-value checks inside one function, and no install when anything is off.
//   c1: movq disp8(%rdi),%r8 / lea disp32(%r8),%rdi / movl disp32(%rcx),%edx
//       -> processor.pset, pset.main_rq, processor.bound_rq
//   c2: cmpl $0,disp8(%rdi)          run_queue.count      c3: movq disp8(%rdi,%rax,8)  run_queue.queues
//   c4: movb $1,disp8(%rcx)          processor.must_idle   a1: movq disp32(%rsi),%r14   thread.bound_processor
static bool matchAt(const uint8_t *p, const uint8_t *pat, uint64_t wild, size_t n);
static uint32_t readDisp(const uint8_t *p, size_t off, size_t len);
static bool hasBytes(mach_vm_address_t fn, size_t len, const uint8_t *pat, size_t n);
static bool resolveDualqOffsets(mach_vm_address_t ct, mach_vm_address_t av, mach_vm_address_t fn) {
	static const uint8_t c1[] {0x4c, 0x8b, 0x47, 0, 0x49, 0x8d, 0xb8, 0, 0, 0, 0, 0x8b, 0x91, 0, 0, 0, 0};
	constexpr uint64_t c1w = (1ULL << 3) | (1ULL << 7) | (1ULL << 8) | (1ULL << 9) | (1ULL << 10) |
	                         (1ULL << 13) | (1ULL << 14) | (1ULL << 15) | (1ULL << 16);
	static const uint8_t c2[] {0x83, 0x7f, 0, 0x00}; constexpr uint64_t c2w = 1ULL << 2;
	static const uint8_t c3[] {0x48, 0x8b, 0x44, 0xc7, 0}; constexpr uint64_t c3w = 1ULL << 4;
	static const uint8_t c4[] {0xc6, 0x41, 0, 0x01}; constexpr uint64_t c4w = 1ULL << 2;
	static const uint8_t a1[] {0x4c, 0x8b, 0xb6, 0, 0, 0, 0};
	constexpr uint64_t a1w = (1ULL << 3) | (1ULL << 4) | (1ULL << 5) | (1ULL << 6);
	static const uint8_t p1[] {0x8b, 0x46, 0}; constexpr uint64_t p1w = 1ULL << 2;

	const auto *c = reinterpret_cast<const uint8_t *>(ct);
	const auto *a = reinterpret_cast<const uint8_t *>(av);
	const auto *f = reinterpret_cast<const uint8_t *>(fn);

	size_t at = 0;
	bool found = false;
	for (size_t i = 0; i + sizeof(c1) <= 0x200 && !found; i++)
		if (matchAt(c + i, c1, c1w, sizeof(c1))) { at = i; found = true; }
	if (!found) return false;
	const uint32_t pset = c[at + 3], mainRq = readDisp(c + at, 7, 4), boundRq = readDisp(c + at, 13, 4);
	if (!pset || (pset & 7) || pset > 0x80) return false;
	if ((mainRq & 7) || mainRq < 0x40 || mainRq > 0x400) return false;
	if ((boundRq & 7) || boundRq <= mainRq || boundRq > 0x800) return false;

	// The table's relative layout puts these three shortly after c1 (+83, +96, +292 bytes), so the first
	// in-range candidate from c1 onwards is the right one; anything else stays unresolved.
	auto first = [](const uint8_t *base, size_t from, size_t to, const uint8_t *pat, uint64_t wild, size_t plen,
	               size_t dispAt, size_t dispLen, uint32_t lo, uint32_t hi, uint32_t above) -> uint32_t {
		for (size_t i = from; i + plen <= to; i++) {
			if (!matchAt(base + i, pat, wild, plen)) continue;
			const uint32_t v = dispLen == 1 ? base[i + dispAt] : readDisp(base, i + dispAt, dispLen);
			if (v >= lo && v <= hi && (!above || v > above)) return v;
		}
		return 0;
	};
	const uint32_t count = first(c, at, at + 0x300, c2, c2w, sizeof(c2), 2, 1, 0x08, 0x80, 0);
	const uint32_t queues = first(c, at, at + 0x300, c3, c3w, sizeof(c3), 4, 1, 0x08, 0x100, count);
	const uint32_t mustIdle = first(c, at, at + 0x300, c4, c4w, sizeof(c4), 2, 1, 0x40, 0xff, pset);
	const uint32_t boundProc = first(a, 0, 0x20, a1, a1w, sizeof(a1), 3, 4, 0x100, 0x800, 0);
	(void)p1w;
	if (!count || !queues || !mustIdle || !boundProc || (boundProc & 7)) return false;
	// processor.current_pri stays table-only: "mov disp8(%rsi),%eax" is too generic to pin safely.
	if (!hasBytes(fn, 0x400, p1, sizeof(p1))) return false;

	kProcPset = pset; kPsetMainRq = mainRq; kProcBoundRq = boundRq;
	kRqCount = count; kRqQueues = queues; kProcMustIdle = mustIdle;
	kThBoundProc = boundProc;
	return true;
}

// ---- hw.perflevel
static volatile int gPerfOn = 2;   // 0 off, 1 all, 2 all but machdep.cpu totals (default: About This Mac maps machdep.cpu.core_count + SMBIOS type to a marketing name, 10 cores -> "Xeon W 10-Core"), 3 all but hw.physicalcpu
static uint32_t gTyLog[2] {}, gTyPhys[2] {}, gTyL2Share[2] {}, gTyCache[2][4] {};
static sysctl_handler_t gHwGeneric = nullptr;
static constexpr int kHwNPerf = 10 | (1 << 30), kHwPerfFlag = 1 << 29;   // HW_NPERFLEVELS, CTLHW_PERFLEVEL (kern_mib.c)
static int perfHandler SYSCTL_HANDLER_ARGS {
	if (!gPerfOn) return gHwGeneric(oidp, arg1, arg2, req);
	if (arg2 == kHwNPerf) return sysctl_handle_int(oidp, nullptr, 2, req);
	if (!(arg2 & kHwPerfFlag)) return gHwGeneric(oidp, arg1, arg2, req);
	const int t = (int)(intptr_t)arg1 == 1 ? 1 : 0;
	int v;
	switch (arg2 & 0xff) {
	case 11: case 12: v = (int)gTyPhys[t]; break;          // physicalcpu(_max)
	case 13: case 14: v = (int)gTyLog[t]; break;           // logicalcpu(_max)
	case 15: v = (int)gTyCache[t][0]; break;               // l1icachesize
	case 16: v = (int)gTyCache[t][1]; break;               // l1dcachesize
	case 17: v = (int)gTyCache[t][2]; break;               // l2cachesize
	case 18: v = (int)gTyL2Share[t]; break;                // cpusperl2
	case 19: v = (int)gTyCache[t][3]; break;               // l3cachesize
	case 20: v = (int)(gTyLog[0] + gTyLog[1]); break;      // cpusperl3
	case 21: { char nm[16]; strlcpy(nm, t ? "Efficiency" : "Performance", sizeof(nm)); return sysctl_handle_string(oidp, nm, 0, req); }
	default: return gHwGeneric(oidp, arg1, arg2, req);
	}
	return sysctl_handle_int(oidp, nullptr, v, req);
}

// ---- package totals: the kernel builds its topology from CPUID leaf 1/4 "per package" fields, which on hybrid Intel
// are maximum addressable ids (128/128), so it sees 1 thread per core and reports every HT thread as a physical core
// (hw.physicalcpu = machdep.cpu.core_count = 16 on 6P+HT / 4E). The scheduler topology is built before any kext loads
// and stays as is (SMT is handled by the choose_processor hook); only the reported totals are corrected here.
enum { kTopoPhys, kTopoCores, kTopoLogical, kTopoN = 6 };
static sysctl_oid *gTopoOid[kTopoN] {};
static sysctl_handler_t gTopoOrg[kTopoN] {};
static int gTopoKind[kTopoN] {};
static int topoHandler SYSCTL_HANDLER_ARGS {
	for (int i = 0; i < kTopoN; i++) {
		if (gTopoOid[i] != oidp) continue;
		const bool isHw = gTopoKind[i] == kTopoPhys;
		if (!gPerfOn || (gPerfOn == 2 && !isHw) || (gPerfOn == 3 && isHw)) return gTopoOrg[i](oidp, arg1, arg2, req);
		const int v = gTopoKind[i] == kTopoLogical ? (int)(gTyLog[0] + gTyLog[1]) : (int)(gTyPhys[0] + gTyPhys[1]);
		return sysctl_handle_int(oidp, nullptr, v, req);
	}
	return EINVAL;
}

// ---- sysctls
static int modeSysctl SYSCTL_HANDLER_ARGS {
	int v = gMode; const int e = sysctl_handle_int(oidp, &v, 0, req);
	if (!e && req->newptr) {
		if (gState != 1) return EINVAL;
		gMode = v < 0 ? 0 : v > 4 ? 4 : v;
		if (gMode == 4 && !gStrictOk) gMode = 3;
		hcLog("mode %d", gMode);
	}
	return e;
}
SYSCTL_PROC(_debug, OID_AUTO, hc_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, modeSysctl, "I", "");
static int statSysctl SYSCTL_HANDLER_ARGS {
	if (req->newptr) {   // any write zeroes the counters; N > 0 also samples occupancy for N seconds (0 stops it)
		char in[16] {};
		const size_t n = req->newlen < sizeof(in) - 1 ? req->newlen : sizeof(in) - 1;
		if (n && SYSCTL_IN(req, in, n)) return EINVAL;
		uint32_t secs = 0;
		for (size_t i = 0; i < n && in[i] >= '0' && in[i] <= '9' && secs < 3600; i++) secs = secs * 10 + (uint32_t)(in[i] - '0');
		if (secs > 3600) secs = 3600;
		gOccEnd = 0;
		for (int c = 0; c < 64; c++) {
			for (int i = 0; i < 10; i++) gStC[c][i] = 0;
			for (int i = 0; i < 3; i++) gSmtC[c][i] = 0;
		}
		for (int i = 0; i < 5; i++) gOcc[i] = 0;
		if (secs && gOccTc && gState == 1) {
			uint64_t end; clock_interval_to_deadline(secs, kSecondScale, &end);
			gOccEnd = end;
			thread_call_enter(gOccTc);
		}
		return 0;
	}
	char s[512];
	int len = snprintf(s, sizeof(s), "state %u%s%s%s mode %d%s P 0x%llx E 0x%llx off %s | bg E/P %llu/%llu | fg P/E %llu/%llu | utility E/P %llu/%llu | strict refused %llu moved %llu swapped %llu boost %llu | smt prim %llu sec-free %llu sec-cont %llu",
	         gState, gStrictOk ? " strict-ok" : "", gSmtAware ? (gSmtOn ? " smt" : " smt-off") : "", gTput ? " tput" : "",
	         gMode, gPowerAuto ? " auto" : "", gPMask, gEMask, gOffResolved ? "sig" : "tab",
	         hcStSum(0), hcStSum(1), hcStSum(2), hcStSum(3), hcStSum(4), hcStSum(5), hcStSum(6), hcStSum(7), hcStSum(8), hcStSum(9),
	         hcSmtSum(0), hcSmtSum(1), hcSmtSum(2));
	if (const uint64_t ns = gOcc[0]; ns && len > 0 && (size_t)len < sizeof(s)) {
		auto avg = [ns](uint64_t v) { return v * 100 / ns; };   // hundredths of a core
		const uint64_t p = avg(gOcc[1]), h = avg(gOcc[2]), e = avg(gOcc[3]), w = gOcc[4] * 100 / ns;
		snprintf(s + len, sizeof(s) - (size_t)len, " | occ%s %llu smp: P %llu.%02llu/%u (HT pair %llu.%02llu) E %llu.%02llu/%u, E idle while HT pair busy %llu%%",
		         gOccEnd ? " running" : "", ns, p / 100, p % 100, (unsigned)__builtin_popcountll(gSmtAware ? gPPrimMask : gPMask),
		         h / 100, h % 100, e / 100, e % 100, (unsigned)__builtin_popcountll(gEMask), w);
	}
	return sysctl_handle_string(oidp, s, 0, req);
}
SYSCTL_PROC(_debug, OID_AUTO, hc_stat, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, statSysctl, "A", "");
static int perfSysctl SYSCTL_HANDLER_ARGS {
	int v = gPerfOn; const int e = sysctl_handle_int(oidp, &v, 0, req);
	if (!e && req->newptr) gPerfOn = v >= 0 && v <= 3 ? v : 1;
	return e;
}
SYSCTL_PROC(_debug, OID_AUTO, hc_perf, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, perfSysctl, "I", "");
static char gKver[128] {};
static int kverSysctl SYSCTL_HANDLER_ARGS { return sysctl_handle_string(oidp, gKver, 0, req); }
SYSCTL_PROC(_debug, OID_AUTO, hc_kver, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, kverSysctl, "A", "");
static int logSysctl SYSCTL_HANDLER_ARGS { return sysctl_handle_string(oidp, gLog, 0, req); }
SYSCTL_PROC(_debug, OID_AUTO, hc_log, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, logSysctl, "A", "");
static int boostSysctl SYSCTL_HANDLER_ARGS {
	int v = (int)gBoostThresh;
	const int e = sysctl_handle_int(oidp, &v, 0, req);
	if (!e && req->newptr) {
		if (v < 0 || v > 4096) return EINVAL;
		gBoostThresh = (uint32_t)v;
		gBoostHits = 0;
		gBoostEnd = 0;
		hcLog("strict guard threshold %d", v);
	}
	return e;
}
SYSCTL_PROC(_debug, OID_AUTO, hc_boost, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, boostSysctl, "I", "");
static int hwpSysctl SYSCTL_HANDLER_ARGS { return sysctl_handle_string(oidp, gHwpRep, 0, req); }
SYSCTL_PROC(_debug, OID_AUTO, hc_hwp, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, hwpSysctl, "A", "");
static int selftestSysctl SYSCTL_HANDLER_ARGS {
	char s[256];
	int ok = gPMask && gEMask && !(gPMask & gEMask) && kMigOff == kPrefOff + 8 && kSchedPriOff && kProcPrimary;
	for (uint64_t m = gPSecMask; m && ok; m &= m - 1) {
		const uint32_t id = (uint32_t)__builtin_ctzll(m);
		if (id >= 64 || !((gPPrimMask >> gSib[id]) & 1)) ok = 0;
	}
	if (gPPrimMask & gPSecMask) ok = 0;
	snprintf(s, sizeof(s), "%s state %u off %s pref 0x%x mig 0x%x pri 0x%x prim 0x%x pset 0x%x mainrq 0x%x boundrq 0x%x rq 0x%x/0x%x mustidle 0x%x boundproc 0x%x curpri 0x%x",
	         ok ? "ok" : "FAIL", gState, gOffResolved ? "sig" : "tab", kPrefOff, kMigOff, kSchedPriOff, kProcPrimary,
	         kProcPset, kPsetMainRq, kProcBoundRq, kRqCount, kRqQueues, kProcMustIdle, kThBoundProc, kProcCurPri);
	return sysctl_handle_string(oidp, s, 0, req);
}
SYSCTL_PROC(_debug, OID_AUTO, hc_selftest, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, selftestSysctl, "A", "");
static int smtSysctl SYSCTL_HANDLER_ARGS {
	int v = gSmtOn; const int e = sysctl_handle_int(oidp, &v, 0, req);
	if (!e && req->newptr) { gSmtOn = v ? 1 : 0; hcLog("smt %s", gSmtOn ? "on" : "off"); }
	return e;
}
SYSCTL_PROC(_debug, OID_AUTO, hc_smt, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, smtSysctl, "I", "");
static int tputSysctl SYSCTL_HANDLER_ARGS {
	int v = gTput; const int e = sysctl_handle_int(oidp, &v, 0, req);
	if (!e && req->newptr) { gTput = v ? 1 : 0; hcLog("throughput %s", gTput ? "on" : "off"); }
	return e;
}
SYSCTL_PROC(_debug, OID_AUTO, hc_tput, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, tputSysctl, "I", "");
// ---- power source: the battery service is published once at boot (the publish notification does NOT fire again on
// plug/unplug), so it is kept retained and its ExternalConnected is polled every 5 s. The mode is changed only when the
// source changes (or auto is turned on), so a manual debug.hc_mode stays until the next plug/unplug.
// ---- EPB (Energy Performance Bias, MSR 0x1b0) management, absorbed from IntelSpeedShiftEPP.
static bool gEpbOn = true;
static uint8_t gEpbAc = 0, gEpbBat = 10, gEpbBatLow = 12;
static int gBatLowThresh = 20;
// ---- EPP tiers for power source (absorbed from IntelSpeedShiftEPP), applied on top of profile.
static uint8_t gEppBatP = 0xb0, gEppBatE = 0xd0, gEppBatLowP = 0xc8, gEppBatLowE = 0xe0;
static uint8_t gEppTargetP = 0, gEppTargetE = 0;
static IOService *gPwrSrc = nullptr;
static IONotifier *gWakeNotifier = nullptr;
static thread_call_t gDriftTc = nullptr;
static thread_call_t gWakeTc = nullptr;
static void hcRegisterWake();
static bool gDriftOn = false;
static thread_call_t gPwrTc = nullptr;
static volatile int gLastAC = -1;
static void hcSetEpb(uint8_t);
static void hcEppApply(void *);
static void hcAdjustEppForPower();
static void pl1Apply();   // package PL1 in MCHBAR, defined with the other power code below
static int gBatPctOverride = -1;   // -1 = auto-detect from AppleSmartBattery
static int hcBatteryPercent() {
	if (gBatPctOverride >= 0) return gBatPctOverride;
	if (!gPwrSrc) return 100;
	// Prefer StateOfCharge inside BatteryData (some batteries report CurrentCapacity=0).
	auto bd = OSDynamicCast(OSDictionary, gPwrSrc->getProperty("BatteryData"));
	if (bd) {
		auto soc = OSDynamicCast(OSNumber, bd->getObject("StateOfCharge"));
		if (soc) return (int)soc->unsigned32BitValue();
	}
	auto cur = OSDynamicCast(OSNumber, gPwrSrc->getProperty("CurrentCapacity"));
	auto mx = OSDynamicCast(OSNumber, gPwrSrc->getProperty("MaxCapacity"));
	if (cur && mx && mx->unsigned32BitValue() > 0) {
		int pct = (int)((cur->unsigned64BitValue() * 100ULL) / mx->unsigned64BitValue());
		if (pct == 0) pct = 100;   // unknown capacity, avoid false low-battery
		return pct;
	}
	return 100;
}
static void pwrCheck() {
	if (gState != 1 || !gPwrSrc) return;
	auto conn = OSDynamicCast(OSBoolean, gPwrSrc->getProperty("ExternalConnected"));
	if (!conn) return;
	const int ac = conn->isTrue() ? 1 : 0;
	// battery level for low-battery tier
	int pct = hcBatteryPercent();
	if (ac == gLastAC) return;
	gLastAC = ac;
	// EPB management (absorbed from IntelSpeedShiftEPP): AC / battery / low battery.
	if (gEpbOn) {
		uint8_t target = ac ? gEpbAc : (pct <= gBatLowThresh ? gEpbBatLow : gEpbBat);
		hcSetEpb(target);
	}
	// EPP adapts to power source on top of the active profile.
	hcAdjustEppForPower();
	// The source is recorded even without auto mode, so debug.hc_telemetry reports a real "ac" value;
	// only the mode change below belongs to the auto-mode feature.
	if (!gPowerAuto) return;
	int m = ac ? gAcMode : gBatMode;
	m = m < 0 ? 0 : m > 4 ? 4 : m;
	if (m == 4 && !gStrictOk) m = 3;
	gMode = m;
	hcLog("power %s -> mode %d", ac ? "AC" : "battery", gMode);
}
static void hcThermalStep();
static void hcEpbDrift() {
	if (!gEpbOn || gLastAC < 0) return;
	int pct = 100;
	if (!gLastAC && gPwrSrc) {
		auto cur = OSDynamicCast(OSNumber, gPwrSrc->getProperty("CurrentCapacity"));
		auto mx = OSDynamicCast(OSNumber, gPwrSrc->getProperty("MaxCapacity"));
		if (cur && mx && mx->unsigned32BitValue() > 0)
			pct = (int)((cur->unsigned64BitValue() * 100ULL) / mx->unsigned64BitValue());
	}
	uint8_t target = gLastAC ? gEpbAc : (pct <= gBatLowThresh ? gEpbBatLow : gEpbBat);
	hcSetEpb(target);
}
static void pwrTick(thread_call_param_t, thread_call_param_t) {
	pl1Apply();   // re-applies the MMIO PL1 every round if something changed it
	pwrCheck();
	hcThermalStep();
	uint64_t dl; clock_interval_to_deadline(5, kSecondScale, &dl); thread_call_enter_delayed(gPwrTc, dl);
}
// power auto-mode: "bat,ac" e.g. "4,2" or "0" to disable
static int powerSysctl SYSCTL_HANDLER_ARGS {
	char buf[16];
	snprintf(buf, sizeof(buf), gPowerAuto ? "%d,%d" : "0", gBatMode, gAcMode);
	const int e = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (!e && req->newptr) {
		int b, a;
		if (buf[0] == '0' && (buf[1] == 0 || buf[1] == '\n')) {
			gPowerAuto = false;
			hcLog("power auto off");
		} else if (sscanf(buf, "%d,%d", &b, &a) == 2 && b >= 0 && b <= 4 && a >= 0 && a <= 4) {
			gBatMode = b; gAcMode = a; gLastAC = -1; gPowerAuto = true;
			hcLog("power auto bat=%d ac=%d", gBatMode, gAcMode);
			pwrCheck();
		}
	}
	return e;
}
SYSCTL_PROC(_debug, OID_AUTO, hc_power, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, powerSysctl, "A", "");

// ---- package PL1 in MCHBAR (upstream 0.4.x, opt-in). The package limit exists twice: MSR 0x610 and the MMIO copy
// PKG_RAPL_LIMIT at MCHBAR + 0x59A0, and the CPU obeys the lower of the two. Many laptop BIOSes pin the MMIO copy to
// the TDP and leave the real limit to vendor software, which macOS does not have, so a profile that writes only the
// MSR changes nothing. hcpl1=B,A raises the MMIO PL1 on battery and on AC. Only the PL1 field and its enable bit are
// written: never the MSR from here, never PL2, the time windows or a BIOS-locked register.
//   hcpl1=B,A    watts (10-250), 0 = keep the BIOS value, "msr" = copy the MSR PL1 (e.g. hcpl1=55,157 or 0,msr)
//   debug.hc_pl1 (root) "B,A" auto, "N" manual watts, "off" restores the BIOS value
//   debug.hc_pl1_info   both copies, the effective limit, lock bits, TDP, cTDP levels and the write counters
static constexpr int kPl1Bios = 0, kPl1Msr = -1;
static int gPl1Bat = kPl1Bios, gPl1Ac = kPl1Bios, gPl1Manual = 0;
static bool gPl1On = false;
static volatile uint32_t *gMch = nullptr;
static IOMemoryMap *gMchMap = nullptr;
static uint32_t gPl1Orig = 0, gPl1Unit = 3;   // BIOS value of the MMIO low dword; power unit = 1/2^n W (MSR 0x606)
static int gPl1Src = -1;                       // -1 unknown, 0 battery, 1 AC, 2 no battery (treated as AC)
static uint32_t gPl1St[4] {};                  // writes, rewrites, rounds, mapping failures
static inline uint32_t pwW(uint32_t raw) { return (raw & 0x7FFF) >> gPl1Unit; }   // power field -> whole watts
static bool pl1MsrOk() {   // 0x606/0x610 exist only where HWP does; reading them elsewhere is a #GP panic
	uint32_t a, b, c, d;
	cpuidx(6, 0, a, b, c, d);
	return (a >> 7) & 1;
}
static volatile uint32_t *mchMap() {
	if (gMch) return gMch;
	IOPCIDevice *hb = nullptr;
	if (auto it = IOService::getMatchingServices(IOService::serviceMatching("IOPCIDevice"))) {
		while (auto o = it->getNextObject()) {
			auto d = OSDynamicCast(IOPCIDevice, o);
			if (d && !d->getBusNumber() && !d->getDeviceNumber() && !d->getFunctionNumber()) { hb = d; hb->retain(); break; }
		}
		it->release();
	}
	if (!hb) { gPl1St[3]++; return nullptr; }
	const uint64_t mb = (uint64_t(hb->configRead32(0x4C)) << 32) | hb->configRead32(0x48);
	const uint16_t vendor = hb->configRead16(0);
	hb->release();
	if (vendor != 0x8086 || !(mb & 1) || !pl1MsrOk()) { gPl1St[3]++; return nullptr; }   // Intel host bridge, MCHBAR on
	// physical address: withAddressRange() would treat it as virtual and panic
	auto md = IOMemoryDescriptor::withPhysicalAddress((mb & ~0x7FFFULL) + 0x5000, 0x1000, kIODirectionInOut);
	if (!md) { gPl1St[3]++; return nullptr; }
	gMchMap = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache); md->release();
	if (!gMchMap) { gPl1St[3]++; return nullptr; }
	gMch = reinterpret_cast<volatile uint32_t *>(gMchMap->getVirtualAddress());
	gPl1Orig = gMch[0x9A0 / 4];
	gPl1Unit = uint32_t(rdmsr64(kMsrPkgPowerUnit) & 0xF);
	hcLog("pl1: MCHBAR 0x%llx, MMIO PL1 %u W (BIOS), MSR PL1 %u W%s", mb & ~0x7FFFULL, pwW(gPl1Orig),
	      pwW(uint32_t(rdmsr64(kMsrPkgPowerLimit))), (gMch[0x9A4 / 4] >> 31) ? ", MMIO locked: will not write" : "");
	return gMch;
}
static uint32_t pl1Field(int w) {   // target power field (unit steps); 0 = BIOS value
	if (w == kPl1Msr) { const uint32_t m = uint32_t(rdmsr64(kMsrPkgPowerLimit)); return (m & 0x8000) ? (m & 0x7FFF) : 0; }
	return w > 0 ? uint32_t(w) << gPl1Unit : 0;
}
static void pl1Apply() {
	gPl1St[2]++;
	if (!gPl1On) return;
	auto p = mchMap();
	if (!p || (p[0x9A4 / 4] >> 31)) return;
	int src = 2;
	if (gPwrSrc) if (auto c = OSDynamicCast(OSBoolean, gPwrSrc->getProperty("ExternalConnected"))) src = c->isTrue() ? 1 : 0;
	const bool same = src == gPl1Src; gPl1Src = src;
	const int w = gPl1Manual > 0 ? gPl1Manual : src ? gPl1Ac : gPl1Bat;
	const uint32_t f = pl1Field(w), cur = p[0x9A0 / 4];
	const uint32_t want = f ? ((cur & ~0x7FFFu) | f | 0x8000u) : gPl1Orig;
	if (cur == want) return;
	if (same && gPl1St[0]) gPl1St[1]++;   // same source, value changed under us
	p[0x9A0 / 4] = want; gPl1St[0]++;
	hcLog("pl1: %s -> %u W", src == 0 ? "battery" : src == 1 ? "AC" : "no battery", pwW(want));
}
static bool pl1Parse(const char *s, int &v) {   // "msr" or watts (0 or 10..250)
	if (!strncmp(s, "msr", 3)) { v = kPl1Msr; return true; }
	int n = 0; const char *q = s;
	if (*q < '0' || *q > '9') return false;
	while (*q >= '0' && *q <= '9') n = n * 10 + (*q++ - '0');
	if (n && (n < 10 || n > 250)) return false;
	v = n; return true;
}
static bool pl1ParsePair(const char *s, int &b, int &a) {
	const char *c = strchr(s, ',');
	return c && pl1Parse(s, b) && pl1Parse(c + 1, a);
}
static void pl1Fmt(char *t, size_t n, int w) {
	if (w == kPl1Msr) snprintf(t, n, "msr"); else snprintf(t, n, "%d", w);
}
static int pl1Sysctl SYSCTL_HANDLER_ARGS {
	char buf[24], b[8], a[8];
	pl1Fmt(b, sizeof(b), gPl1Bat); pl1Fmt(a, sizeof(a), gPl1Ac);
	if (!gPl1On) snprintf(buf, sizeof(buf), "off");
	else if (gPl1Manual > 0) snprintf(buf, sizeof(buf), "%d", gPl1Manual);
	else snprintf(buf, sizeof(buf), "%s,%s", b, a);
	const int e = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (e || !req->newptr) return e;
	int vb, va;
	if (!strncmp(buf, "off", 3)) {
		gPl1On = false; gPl1Manual = 0;
		if (auto p = mchMap()) if (!(p[0x9A4 / 4] >> 31)) p[0x9A0 / 4] = gPl1Orig;
		hcLog("pl1: off, BIOS value back");
	} else if (pl1ParsePair(buf, vb, va)) {
		gPl1Bat = vb; gPl1Ac = va; gPl1Manual = 0; gPl1Src = -1; gPl1On = true;
		hcLog("pl1: auto %s (battery,AC)", buf);
	} else if (pl1Parse(buf, vb) && vb >= 10) {
		gPl1Manual = vb; gPl1On = true;
		hcLog("pl1: manual %d W", vb);
	} else return EINVAL;
	pl1Apply();
	return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, hc_pl1, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, pl1Sysctl, "A", "");
static int pl1InfoSysctl SYSCTL_HANDLER_ARGS {
	char t[400]; size_t L = 0;
	auto p = mchMap();
	const uint64_t msr = pl1MsrOk() ? rdmsr64(kMsrPkgPowerLimit) : 0;
	const uint32_t mlo = uint32_t(msr), mhi = uint32_t(msr >> 32);
	const char *src = gPl1Src == 0 ? "battery" : gPl1Src == 1 ? "AC" : gPl1Src == 2 ? "no battery (AC)" : "?";
	L += (size_t)snprintf(t + L, sizeof(t) - L, "%s | source %s", gPl1On ? (gPl1Manual > 0 ? "manual" : "auto") : "off", src);
	uint32_t eff = (mlo & 0x8000) ? pwW(mlo) : 0;
	if (p) {
		const uint32_t lo = p[0x9A0 / 4], hi = p[0x9A4 / 4];
		if ((lo & 0x8000) && (!eff || pwW(lo) < eff)) eff = pwW(lo);
		L += (size_t)snprintf(t + L, sizeof(t) - L, " | MMIO PL1 %u W%s PL2 %u W%s (BIOS PL1 %u W) lock %u", pwW(lo), (lo & 0x8000) ? "" : " (off)",
		              pwW(hi), (hi & 0x8000) ? "" : " (off)", pwW(gPl1Orig), hi >> 31);
	} else L += (size_t)snprintf(t + L, sizeof(t) - L, " | MMIO not mapped");
	L += (size_t)snprintf(t + L, sizeof(t) - L, " | MSR PL1 %u W%s PL2 %u W%s lock %u | effective PL1 %u W", pwW(mlo), (mlo & 0x8000) ? "" : " (off)",
	              pwW(mhi), (mhi & 0x8000) ? "" : " (off)", mhi >> 31, eff);
	if (p) L += (size_t)snprintf(t + L, sizeof(t) - L, " | TDP %u W", pwW(p[0x930 / 4]));
	const uint32_t levels = pl1MsrOk() ? uint32_t(rdmsr64(0xCE) >> 33) & 3 : 0u;   // MSR_PLATFORM_INFO: cTDP levels
	if (levels >= 1) L += (size_t)snprintf(t + L, sizeof(t) - L, " | cTDP L1 %u W", pwW(uint32_t(rdmsr64(0x649))));
	if (levels >= 2) L += (size_t)snprintf(t + L, sizeof(t) - L, " L2 %u W", pwW(uint32_t(rdmsr64(0x64A))));
	snprintf(t + L, sizeof(t) - L, " | writes %u rewrites %u", gPl1St[0], gPl1St[1]);
	return sysctl_handle_string(oidp, t, 0, req);
}
SYSCTL_PROC(_debug, OID_AUTO, hc_pl1_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, pl1InfoSysctl, "A", "");

// ---- 6. Power profiles (opt-in: hcprofile=N, debug.hc_profile at runtime). One profile writes three
// things: IA32_HWP_REQUEST min/max/EPP per core type, IA32_PKG_POWER_LIMIT PL1/PL2, and the Energy
// Efficient Turbo bit in MSR_POWER_CTL. Every write keeps the gates from the EPP code above (HWP must
// already be enabled, or the MSR faults) and adds two more: the HWP max is clamped to
// IA32_HWP_CAPABILITIES.Highest read on that CPU, and the package limits are skipped when firmware
// locked the MSR (bit 63), because a write there is silently ignored rather than applied.
// hcthermal=hot,cool adds the hysteresis step: boost drops to safeguard at hot degrees and returns
// only below cool. Nothing here runs unless an argument or the sysctl asks for it.
enum { kProfNormal, kProfBoost, kProfSafeguard, kProfMax };
struct HcProfile { uint8_t pMin, pMax, pEpp, eMin, eMax, eEpp; uint16_t pl1, pl2; bool eeTurbo; };
// Values are HWP performance levels, not MHz: 0x08 = 800 MHz, 0x2D = 4.5 GHz, 0x2F = 4.7 GHz on this
// chip. A level above the CPU's Highest is clamped before the write.
static const HcProfile kHcProfiles[kProfMax] = {
	{0x08, 0x2d, 0x80, 0x08, 0x24, 0x90, 45, 65, true},    // normal
	{0x18, 0x2f, 0x00, 0x10, 0x24, 0x20, 70, 95, false},   // boost
	{0x08, 0x2a, 0x20, 0x08, 0x1c, 0x40, 55, 75, true},    // safeguard
};
static constexpr uint32_t kMsrAperf = 0xe8, kMsrMperf = 0xe7, kMsrThermStatus = 0x19c, kMsrTempTarget = 0x1a2, kMsrEpb = 0x1b0;
static void (*gRdv)(void (*)(void *), void *) = nullptr;
static volatile int gProfile = kProfNormal;
static bool gProfileOn = false;
static int gThermalHot = 0, gThermalCool = 0;
static uint32_t gThermalTrips = 0;
static uint32_t gProfApplied = 0, gProfSkipped = 0, gProfClamped = 0;
static bool gPlOk = false;
static char gPlRep[40] = "off";
static char gProfRep[180] = "off";
static char gEpbRep[60] = "off";
static uint32_t gMHz[64] {};
static uint64_t gPrevMperf[64] {}, gPrevAperf[64] {};
static char gTele[200] = "no sample yet";

static void hcProfApply(void *) {
	const int n = gCpuNumber();
	if (n < 0 || n >= 64) return;
	const uint8_t type = gCoreType[n];
	if (type != 0x40 && type != 0x20) { __sync_fetch_and_add(&gProfSkipped, 1); return; }
	uint32_t a, b, c, d;
	cpuidx(6, 0, a, b, c, d);
	if (!((a >> 7) & 1)) { __sync_fetch_and_add(&gProfSkipped, 1); return; }
	if (!(rdmsr64(kMsrPmEnable) & 1)) { __sync_fetch_and_add(&gProfSkipped, 1); return; }   // HWP off: 0x774 would #GP
	const HcProfile &pf = kHcProfiles[gProfile];
	uint8_t mn = (type == 0x20 ? pf.eMin : pf.pMin);
	uint8_t mx = (type == 0x20 ? pf.eMax : pf.pMax);
	const uint8_t epp = (type == 0x20 ? pf.eEpp : pf.pEpp);
	const uint8_t highest = (uint8_t)(rdmsr64(kMsrHwpCaps) & 0xff);
	if (highest && mx > highest) { mx = highest; __sync_fetch_and_add(&gProfClamped, 1); }
	if (mn > mx) mn = mx;
	const uint64_t req = rdmsr64(kMsrHwpRequest);
	const uint64_t want = (req & ~0xffffffULL) | (uint64_t)mn | ((uint64_t)mx << 8) | ((uint64_t)epp << 24);
	if (want != req) wrmsr64(kMsrHwpRequest, want);
	if ((uint32_t)((rdmsr64(kMsrHwpRequest) >> 8) & 0xff) == mx) __sync_fetch_and_add(&gProfApplied, 1);
	else __sync_fetch_and_add(&gProfSkipped, 1);
}
static bool hcTurboPresent() {   // MSR_POWER_CTL (0x1fc) exists with Turbo; without it the access is a #GP panic
	uint32_t a, b, c, d;
	cpuidx(6, 0, a, b, c, d);
	return (a >> 1) & 1;
}
static bool hcHwpPresent() {   // CPUID.06H:EAX[7]: the HWP and package power MSRs exist
	uint32_t a, b, c, d;
	cpuidx(6, 0, a, b, c, d);
	return (a >> 7) & 1;
}
static void hcSetEeTurbo(bool on) {
	if (!hcTurboPresent()) return;
	uint64_t v = rdmsr64(kMsrPowerCtl);
	if (on) v |= 1ULL << 19; else v &= ~(1ULL << 19);
	wrmsr64(kMsrPowerCtl, v);
}
static bool hcEpbSupported() {
	uint32_t a, b, c, d;
	cpuidx(6, 0, a, b, c, d);
	return (c & (1u << 3)) != 0;
}
static volatile uint8_t gEpbTarget = 0;
static void hcEpbApply(void *) {
	if (!gEpbOn || !hcEpbSupported()) return;
	uint64_t r = rdmsr64(kMsrEpb);
	uint8_t cur = (uint8_t)(r & 0x0f);
	if (cur == gEpbTarget) return;   // no drift, skip write
	wrmsr64(kMsrEpb, (r & ~0x0full) | (gEpbTarget & 0x0f));
}
static void hcSetEpb(uint8_t v) {
	if (!gEpbOn || !hcEpbSupported()) { snprintf(gEpbRep, sizeof(gEpbRep), "unsupported"); return; }
	gEpbTarget = v;
	if (gRdv) gRdv(hcEpbApply, nullptr);
	else hcEpbApply(nullptr);
	snprintf(gEpbRep, sizeof(gEpbRep), "epb %u", v);
}
static void hcEppApply(void *) {
	const int n = gCpuNumber();
	if (n < 0 || n >= 64) return;
	if (gState != 1) return;
	const uint8_t type = gCoreType[n];
	if (type != 0x40 && type != 0x20) return;   // unclassified: never write
	uint32_t a, b, c, d;
	cpuidx(6, 0, a, b, c, d);
	if (!((a >> 7) & 1)) return;   // HWP not present
	if (!((a >> 10) & 1)) return;  // EPP field not present
	if (!(rdmsr64(kMsrPmEnable) & 1)) return;  // HWP not enabled: writing would #GP
	uint8_t epp = (type == 0x20) ? gEppTargetE : gEppTargetP;
	uint64_t r = rdmsr64(kMsrHwpRequest);
	// Clear reserved bits 42-63 and the EPP field 24-31, keep valid fields.
	uint64_t want = r & ((1ULL << 42) - 1);
	want &= ~(0xffULL << 24);
	want |= ((uint64_t)epp << 24);
	if (want != r) wrmsr64(kMsrHwpRequest, want);
}
static void hcAdjustEppForPower() {
	if (gState != 1) return;
	const HcProfile &pf = kHcProfiles[gProfile];
	uint8_t p = pf.pEpp, e = pf.eEpp;
	if (gLastAC == 0) {
		if (p < gEppBatP) p = gEppBatP;
		if (e < gEppBatE) e = gEppBatE;
		int pct = hcBatteryPercent();
		if (pct <= gBatLowThresh) {
			if (p < gEppBatLowP) p = gEppBatLowP;
			if (e < gEppBatLowE) e = gEppBatLowE;
		}
	}
	gEppTargetP = p; gEppTargetE = e;
	if (gRdv) gRdv(hcEppApply, nullptr); else hcEppApply(nullptr);
}
static void hcSetPowerLimits(uint16_t pl1, uint16_t pl2) {
	// A #GP on an absent MSR panics the machine, so both gates are checked before any access: HWP present
	// (CPUID.06H:EAX[7]) for the package power MSRs, and a sane unit exponent for the encoding.
	if (!hcHwpPresent()) { gPlOk = false; snprintf(gPlRep, sizeof(gPlRep), "skipped (no HWP)"); return; }
	if (gPl1On) { gPlOk = false; snprintf(gPlRep, sizeof(gPlRep), "MMIO PL1 active"); return; }
	const uint32_t unit = (uint32_t)(rdmsr64(kMsrPkgPowerUnit) & 0x0f);
	if (unit > 5) { gPlOk = false; snprintf(gPlRep, sizeof(gPlRep), "skipped (unit %u)", unit); return; }
	const uint32_t mult = 1u << unit;   // 1/2^shift W per unit
	uint64_t m = rdmsr64(kMsrPkgPowerLimit);
	if (m & (1ULL << 63)) { gPlOk = false; snprintf(gPlRep, sizeof(gPlRep), "%u/%u locked", pl1, pl2); return; }
	m &= ~(0x7fffULL | (0x7fffULL << 32));            // power limits only: the time windows stay
	m |= ((uint64_t)pl1 * mult & 0x7fffULL) | (1ULL << 15);
	m |= (((uint64_t)pl2 * mult & 0x7fffULL) << 32) | (1ULL << 47);
	wrmsr64(kMsrPkgPowerLimit, m);
	gPlOk = true;
	snprintf(gPlRep, sizeof(gPlRep), "%u/%u W", pl1, pl2);
}
static void hcApplyProfile() {
	const HcProfile &pf = kHcProfiles[gProfile];
	gProfApplied = gProfSkipped = gProfClamped = 0;
	if (gRdv) gRdv(hcProfApply, nullptr);
	hcSetPowerLimits(pf.pl1, pf.pl2);
	hcSetEeTurbo(pf.eeTurbo);
	// EPB follows the profile (absorbed from IntelSpeedShiftEPP).
	gEpbTarget = gProfile == kProfBoost ? 0 : gProfile == kProfSafeguard ? 10 : 6;
	if (gRdv) gRdv(hcEpbApply, nullptr); else hcEpbApply(nullptr);
	snprintf(gEpbRep, sizeof(gEpbRep), "epb %u", gEpbTarget);
	// EPP adapts to power source on top of the profile.
	hcAdjustEppForPower();
	snprintf(gProfRep, sizeof(gProfRep), "%s: hwp applied %u skipped %u clamped %u | pl %s | ee-turbo %s",
	         gProfile == kProfBoost ? "boost" : gProfile == kProfSafeguard ? "safeguard" : "normal",
	         gProfApplied, gProfSkipped, gProfClamped, gPlRep, pf.eeTurbo ? "on" : "off");
	hcLog("profile: %s", gProfRep);
}
static int hcTempC() {
	uint32_t a, b, c, d;
	cpuidx(6, 0, a, b, c, d);
	if (!(a & 1)) return -1;                       // CPUID.06H:EAX[0], digital temperature sensor
	const uint32_t tj = (uint32_t)((rdmsr64(kMsrTempTarget) >> 16) & 0xff);
	const uint32_t ro = (uint32_t)((rdmsr64(kMsrThermStatus) >> 16) & 0x7f);
	if (!ro) return -1;
	return (int)((tj ? tj : 100) - ro);
}
static void hcThermalStep() {
	if (!gThermalHot) return;
	const int t = hcTempC();
	if (t < 0) return;
	if (gProfile == kProfBoost && t >= gThermalHot) {
		gProfile = kProfSafeguard;
		__sync_fetch_and_add(&gThermalTrips, 1);
		hcLog("thermal: %d C >= %d C, safeguard", t, gThermalHot);
		if (gProfileOn) hcApplyProfile();
	} else if (gProfile == kProfSafeguard && t < gThermalCool) {
		gProfile = kProfBoost;
		hcLog("thermal: %d C < %d C, back to boost", t, gThermalCool);
		if (gProfileOn) hcApplyProfile();
	}
}
static void hcSampleCpu(void *) {
	const int n = gCpuNumber();
	if (n < 0 || n >= 64) return;
	if (gEpbOn) hcEpbApply(nullptr);   // drift protection via telemetry path
	uint32_t a, b, c, d;
	cpuidx(6, 0, a, b, c, d);
	if (!(c & 1)) return;                          // CPUID.06H:ECX[0], APERF/MPERF
	const uint64_t mp = rdmsr64(kMsrMperf), ap = rdmsr64(kMsrAperf);
	const uint64_t pmp = gPrevMperf[n], pap = gPrevAperf[n];
	gPrevMperf[n] = mp; gPrevAperf[n] = ap;
	if (!pmp || mp <= pmp) return;
	const uint64_t dm = mp - pmp;
	if (!dm) return;
	const uint32_t base = gCoreType[n] == 0x20 ? 1800 : 2400;   // base clock of this chip, MHz
	gMHz[n] = (uint32_t)(((uint64_t)base * (ap - pap)) / dm);
}
static int profileSysctl SYSCTL_HANDLER_ARGS {
	int v = gProfile;
	const int e = sysctl_handle_int(oidp, &v, 0, req);
	if (!e && req->newptr) {
		if (v == -1) { gProfileOn = false; hcLog("profile off (MSRs left as they are)"); return 0; }
		if (v < 0 || v >= kProfMax) return EINVAL;
		gProfileOn = true;
		gProfile = v;
		hcApplyProfile();
	}
	return e;
}
SYSCTL_PROC(_debug, OID_AUTO, hc_profile, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, profileSysctl, "I", "");
static int telemetrySysctl SYSCTL_HANDLER_ARGS {
	if (gRdv) gRdv(hcSampleCpu, nullptr);
	uint32_t pmax = 0, emax = 0;
	for (int i = 0; i < 64; i++) {
		if (!gProcArray || !gProcArray[i]) continue;
		if (gCoreType[i] == 0x40) { if (gMHz[i] > pmax) pmax = gMHz[i]; }
		else if (gCoreType[i] == 0x20) { if (gMHz[i] > emax) emax = gMHz[i]; }
	}
	snprintf(gTele, sizeof(gTele), "temp %d C | P %u MHz | E %u MHz | profile %d | pl %s | ac %d | thermal %s",
	         hcTempC(), pmax, emax, gProfile, gPlRep, gLastAC,
	         gThermalHot ? "on" : "off");
	return sysctl_handle_string(oidp, gTele, 0, req);
}
SYSCTL_PROC(_debug, OID_AUTO, hc_telemetry, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, telemetrySysctl, "A", "");
static int profrepSysctl SYSCTL_HANDLER_ARGS { return sysctl_handle_string(oidp, gProfRep, 0, req); }
SYSCTL_PROC(_debug, OID_AUTO, hc_profrep, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, profrepSysctl, "A", "");
static int epbSysctl SYSCTL_HANDLER_ARGS { return sysctl_handle_string(oidp, gEpbRep, 0, req); }
SYSCTL_PROC(_debug, OID_AUTO, hc_epb, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, epbSysctl, "A", "");
static int batPctSysctl SYSCTL_HANDLER_ARGS {
	int old = gBatPctOverride;
	int e = sysctl_handle_int(oidp, &gBatPctOverride, 0, req);
	if (!e && req->newptr && gBatPctOverride != old && gPwrTc) thread_call_enter(gPwrTc);
	return e;
}
SYSCTL_PROC(_debug, OID_AUTO, hc_batpct, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, batPctSysctl, "I", "");
static char gEppRep[60] = "off";
static int eppSysctl SYSCTL_HANDLER_ARGS {
	snprintf(gEppRep, sizeof(gEppRep), "P %u E %u", gEppTargetP, gEppTargetE);
	return sysctl_handle_string(oidp, gEppRep, 0, req);
}
SYSCTL_PROC(_debug, OID_AUTO, hc_epp, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, eppSysctl, "A", "");

static bool pwrSourcePublished(void *, void *, IOService *svc, IONotifier *) {
	if (!svc || gPwrSrc) return true;
	svc->retain(); gPwrSrc = svc;
	hcLog("power: watching %s", svc->getName());
	hcRegisterWake();
	if (gPwrTc) thread_call_enter(gPwrTc);
	return true;
}
static void hcWakeCallback(thread_call_param_t, thread_call_param_t) {
	if (gState != 1) return;
	if (gPwrTc) thread_call_enter(gPwrTc);
	if (gProfileOn) hcApplyProfile();
}
static IOReturn hcWakeHandler(void *, void *, UInt32 messageType, IOService *provider, void *, vm_size_t) {
	if (gState != 1) return kIOReturnSuccess;
	if (messageType == kIOMessageSystemHasPoweredOn) {
		if (gWakeTc) thread_call_enter(gWakeTc);
	}
	return kIOReturnSuccess;
}
static void hcDriftCallback(thread_call_param_t, thread_call_param_t) {
	if (!gDriftOn || gState != 1) return;
	if (gRdv) { gRdv(hcEpbApply, nullptr); gRdv(hcEppApply, nullptr); }
	uint64_t ns = 60ULL * 1000 * 1000 * 1000;
	uint64_t abst;
	nanoseconds_to_absolutetime(ns, &abst);
	if (gDriftTc) thread_call_enter_delayed(gDriftTc, mach_absolute_time() + abst);
}
static void hcRegisterWake() {
	if (gWakeNotifier) return;
	OSDictionary *md = IOService::serviceMatching("IOPMrootDomain");
	if (!md) return;
	OSIterator *it = IOService::getMatchingServices(md);
	md->release();
	if (!it) return;
	IOService *root = OSDynamicCast(IOService, it->getNextObject());
	it->release();
	if (!root) return;
	gWakeNotifier = root->registerInterest(gIOGeneralInterest, hcWakeHandler, nullptr);
	if (gWakeNotifier) hcLog("wake: registered on IOPMrootDomain");
}

static bool hasBytes(mach_vm_address_t fn, size_t len, const uint8_t *pat, size_t n) {
	auto p = reinterpret_cast<const uint8_t *>(fn);
	for (size_t i = 0; i + n <= len; i++) if (!memcmp(p + i, pat, n)) return true;
	return false;
}

// ---- offset resolution from instruction bytes. Wildcards mark the displacement that is decoded
// instead of compared, so the same signature keeps working when only the struct layout moves.
static bool matchAt(const uint8_t *p, const uint8_t *pat, uint64_t wild, size_t n) {
	for (size_t i = 0; i < n; i++) if (!((wild >> i) & 1) && p[i] != pat[i]) return false;
	return true;
}
static uint32_t readDisp(const uint8_t *p, size_t off, size_t len) {
	uint32_t v = 0;
	for (size_t i = 0; i < len; i++) v |= (uint32_t)p[off + i] << (8 * i);
	return v;
}
// Derives the four scheduler offsets inside choose_processor_smt:
//   movq disp32(%r13),%rdx   pset.preferred      (migration must be preferred + 8)
//   movq disp32(%r13),%rcx   pset.migration
//   cmpw $0x61,disp32(%r12)  thread.sched_pri
//   movq disp32(%rsi),%r14   processor.processor_primary
// Every candidate must pass the structural checks below (alignment and plausible range); the first
// window that does is used. Failure means the caller must not install the scheduler hook.
static bool resolveChooseOffsets(mach_vm_address_t fn) {
	static const uint8_t sPref[] {0x49, 0x8b, 0x95, 0, 0, 0, 0};
	static const uint8_t sMig[]  {0x49, 0x8b, 0x8d, 0, 0, 0, 0};
	static const uint8_t sPri[]  {0x66, 0x41, 0x83, 0xbc, 0x24, 0, 0, 0, 0, 0x61};
	static const uint8_t sPrim[] {0x4c, 0x8b, 0xb6, 0, 0, 0, 0};
	constexpr uint64_t w3 = (1ULL << 3) | (1ULL << 4) | (1ULL << 5) | (1ULL << 6);   // disp32 after 3 bytes
	constexpr uint64_t w5 = w3 << 2;                                                // disp32 after 5 bytes
	const auto *p = reinterpret_cast<const uint8_t *>(fn);
	const size_t win = 0x400;
	for (size_t i = 0; i + 7 <= win; i++) {
		if (!matchAt(p + i, sPref, w3, 7)) continue;
		const uint32_t pref = readDisp(p + i, 3, 4);
		if ((pref & 7) || pref < 0x400 || pref > 0x1000) continue;
		bool migOk = false;
		for (size_t j = 0; j + 7 <= win && !migOk; j++)
			migOk = matchAt(p + j, sMig, w3, 7) && readDisp(p + j, 3, 4) == pref + 8;
		if (!migOk) continue;
		bool priOk = false, primOk = false;
		uint32_t pri = 0, prim = 0;
		for (size_t j = 0; j + 10 <= win; j++)
			if (matchAt(p + j, sPri, w5, 10)) {
				const uint32_t v = readDisp(p + j, 5, 4);
				if (!(v & 1) && v >= 0x200 && v <= 0x800) { pri = v; priOk = true; }
			}
		for (size_t j = 0; j + 7 <= win; j++)
			if (matchAt(p + j, sPrim, w3, 7)) {
				const uint32_t v = readDisp(p + j, 3, 4);
				if (!(v & 7) && v >= 0x400 && v <= 0x800) { prim = v; primOk = true; }
			}
		if (!priOk || !primOk || pri == prim) continue;
		kPrefOff = pref; kMigOff = pref + 8; kSchedPriOff = pri; kProcPrimary = prim;
		gOffResolved = true;
		return true;
	}
	return false;
}

// ---- Activity Monitor labels (10 s after start: the ACPI processor nubs do not exist yet when the patcher loads)
static void dtLabel(thread_call_param_t, thread_call_param_t) {
	auto cpus = IORegistryEntry::fromPath("/cpus", gIODTPlane);
	if (!cpus) { hcLog("labels: IODeviceTree:/cpus not found"); return; }
	uint32_t extra = 64, marked = 0;
	auto it = cpus->getChildIterator(gIODTPlane);
	while (auto c = it ? OSDynamicCast(IORegistryEntry, it->getNextObject()) : nullptr) {
		const char *loc = c->getLocation();
		int cpu = -1;
		if (loc && *loc) {
			uint32_t apic = 0; bool ok = true;
			for (const char *q = loc; *q; q++) {
				const char h = *q; uint32_t v;
				if (h >= '0' && h <= '9') v = (uint32_t)(h - '0'); else if (h >= 'a' && h <= 'f') v = (uint32_t)(h - 'a' + 10);
				else if (h >= 'A' && h <= 'F') v = (uint32_t)(h - 'A' + 10); else { ok = false; break; }
				apic = apic * 16 + v;
			}
			for (uint32_t n = 0; ok && n < 64; n++)
				if ((((gPMask | gEMask) >> n) & 1) && gApic[n] == apic) { cpu = (int)n; break; }
		}
		if (cpu >= 0) {
			if (auto ct = OSData::withBytes((gPMask >> cpu) & 1 ? "P" : "E", 2)) { c->setProperty("cluster-type", ct); ct->release(); }
			marked++;
		}
		if (auto num = OSNumber::withNumber(cpu >= 0 ? (uint32_t)cpu : extra++, 32)) { c->setProperty("logical-cpu-id", num); num->release(); }
	}
	OSSafeReleaseNULL(it);
	cpus->release();
	hcLog("labels: %u CPUs marked in IODeviceTree:/cpus (+%u unused ACPI processors moved last)", marked, extra - 64);
}

static sysctl_oid *oidFind(sysctl_oid_list *l, const char *name) {
	if (!l) return nullptr;
	for (sysctl_oid *o = SLIST_FIRST(l); o; o = SLIST_NEXT(o, oid_link)) if (o->oid_name && !strcmp(o->oid_name, name)) return o;
	return nullptr;
}

// Activity Monitor labels: installed whether or not hw.perflevel1 exists in the kernel (upstream 0.4.2), so the
// P/E marks do not depend on the perflevel patch succeeding.
static void labelInstall() {
	if (checkKernelArgument("-hcperfoff")) return;
	if (auto tc = thread_call_allocate(dtLabel, nullptr)) {
		uint64_t dl; clock_interval_to_deadline(10, kSecondScale, &dl);
		thread_call_enter_delayed(tc, dl);
	}
}

static void perfInstall(KernelPatcher &patcher) {
	if (checkKernelArgument("-hcperfoff")) return;
	int pv;
	if (PE_parse_boot_argn("hcperf", &pv, sizeof(pv)) && pv >= 0 && pv <= 3) gPerfOn = pv;
	for (int t = 0; t < 2; t++) {
		const uint64_t m = t == 0 ? gPMask : gEMask;
		uint32_t cores[64], l2s[64], nc = 0, nl = 0;
		for (uint32_t i = 0; i < 64; i++) {
			if (!((m >> i) & 1)) continue;
			gTyLog[t]++;
			bool dc = false, dl = false;
			for (uint32_t k = 0; k < nc; k++) if (cores[k] == gCoreId[i]) dc = true;
			for (uint32_t k = 0; k < nl; k++) if (l2s[k] == gL2Id[i]) dl = true;
			if (!dc) cores[nc++] = gCoreId[i];
			if (!dl) l2s[nl++] = gL2Id[i];
			if (!gTyCache[t][0]) for (int c = 0; c < 4; c++) gTyCache[t][c] = gCache[i][c];
		}
		gTyPhys[t] = nc;
		gTyL2Share[t] = nl ? gTyLog[t] / nl : 1;
	}
	if (!gTyLog[0] || !gTyLog[1] || !gTyPhys[0] || !gTyPhys[1] || !gTyCache[0][1] || !gTyCache[1][1]) { hcLog("perflevel: incomplete topology"); return; }
	auto root = reinterpret_cast<sysctl_oid_list *>(patcher.solveSymbol(KernelPatcher::KernelID, "_sysctl__children")); patcher.clearError();
	sysctl_oid *hw = oidFind(root, "hw");
	if (!hw || (hw->oid_kind & CTLTYPE) != CTLTYPE_NODE) { hcLog("perflevel: hw node not found"); return; }
	auto hwl = static_cast<sysctl_oid_list *>(hw->oid_arg1);
	sysctl_oid *np = oidFind(hwl, "nperflevels"), *pl[2] {oidFind(hwl, "perflevel0"), oidFind(hwl, "perflevel1")};
	if (!np || np->oid_arg2 != kHwNPerf || !np->oid_handler || !pl[0] || !pl[1]) { hcLog("perflevel: nodes differ"); return; }
	gHwGeneric = np->oid_handler;
	sysctl_oid *todo[40]; int nt = 0;
	for (int lv = 0; lv < 2; lv++)
		for (sysctl_oid *o = SLIST_FIRST(static_cast<sysctl_oid_list *>(pl[lv]->oid_arg1)); o; o = SLIST_NEXT(o, oid_link)) {
			if (o->oid_handler != gHwGeneric || !(o->oid_arg2 & kHwPerfFlag) || (int)(intptr_t)o->oid_arg1 != lv || nt >= 39) {
				hcLog("perflevel: child %s differs", o->oid_name ? o->oid_name : "?"); return;
			}
			todo[nt++] = o;
		}
	todo[nt++] = np;
	// package totals (hw.physicalcpu(_max), machdep.cpu.core_count / cores_per_package / logical_per_package)
	int ntp = 0;
	auto addTopo = [&](sysctl_oid_list *l, const char *name, int kind) {
		sysctl_oid *o = l ? oidFind(l, name) : nullptr;
		if (!o || !o->oid_handler || (o->oid_kind & CTLTYPE) != CTLTYPE_INT || ntp >= kTopoN) { hcLog("topology: %s not found", name); return; }
		gTopoOid[ntp] = o; gTopoOrg[ntp] = o->oid_handler; gTopoKind[ntp] = kind; ntp++;
	};
	addTopo(hwl, "physicalcpu", kTopoPhys);
	addTopo(hwl, "physicalcpu_max", kTopoPhys);
	sysctl_oid *md = oidFind(root, "machdep"), *mc = nullptr;
	if (md && (md->oid_kind & CTLTYPE) == CTLTYPE_NODE) mc = oidFind(static_cast<sysctl_oid_list *>(md->oid_arg1), "cpu");
	auto mcl = mc && (mc->oid_kind & CTLTYPE) == CTLTYPE_NODE ? static_cast<sysctl_oid_list *>(mc->oid_arg1) : nullptr;
	addTopo(mcl, "core_count", kTopoCores);
	addTopo(mcl, "cores_per_package", kTopoCores);
	addTopo(mcl, "logical_per_package", kTopoLogical);
	// static sysctl oids are in __DATA_CONST (read-only after boot): a plain store panics
	if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS) { hcLog("perflevel: kernel write denied"); return; }
	for (int i = 0; i < nt; i++) todo[i]->oid_handler = perfHandler;
	for (int i = 0; i < ntp; i++) gTopoOid[i]->oid_handler = topoHandler;
	MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);
	sysctl_register_oid(&sysctl__debug_hc_perf);
	hcLog("topology: %d totals -> %u cores / %u threads", ntp, gTyPhys[0] + gTyPhys[1], gTyLog[0] + gTyLog[1]);
	hcLog("perflevel: %d nodes; P %u log/%u phys L1d %u L2 %u x%u, E %u log/%u phys L1d %u L2 %u x%u", nt,
	      gTyLog[0], gTyPhys[0], gTyCache[0][1], gTyCache[0][2], gTyL2Share[0], gTyLog[1], gTyPhys[1], gTyCache[1][1], gTyCache[1][2], gTyL2Share[1]);
}

static void schedInstall(KernelPatcher &patcher, mach_vm_address_t fn) {
	if (checkKernelArgument("-hcschedoff")) { hcLog("scheduler: off (-hcschedoff)"); return; }
	static const uint8_t pPref[] {0x49, 0x8b, 0x95, 0xa0, 0x08, 0x00, 0x00};                      // movq 0x8a0(%r13),%rdx
	static const uint8_t pMig[] {0x49, 0x8b, 0x8d, 0xa8, 0x08, 0x00, 0x00};                       // movq 0x8a8(%r13),%rcx
	static const uint8_t pPri[] {0x66, 0x41, 0x83, 0xbc, 0x24, 0x34, 0x04, 0x00, 0x00, 0x61};     // cmpw $0x61,0x434(%r12)
	static const uint8_t pPrim[] {0x4c, 0x8b, 0xb6, 0x18, 0x06, 0x00, 0x00};                      // movq 0x618(%rsi),%r14
	const bool tableMatch = hasBytes(fn, 0x400, pPref, sizeof(pPref)) && hasBytes(fn, 0x400, pMig, sizeof(pMig)) &&
	                        hasBytes(fn, 0x400, pPri, sizeof(pPri)) && hasBytes(fn, 0x40, pPrim, sizeof(pPrim));
	const bool forceTable = checkKernelArgument("-hcnoresolve"), forceResolve = checkKernelArgument("-hcresolve");
	const bool forceAny = checkKernelArgument("-hcforce");
	if (forceTable && !tableMatch) {
		gState = 7; hcLog("offsets: -hcnoresolve and the 25G332/25G342 table does not match this kernel; scheduler not hooked"); return;
	}
	if ((forceResolve || !tableMatch) && !forceTable) {
		if (!resolveChooseOffsets(fn) && !forceAny) {
			gState = 7; hcLog("offsets: choose_processor_smt signatures unresolved or ambiguous, scheduler not hooked"); return;
		} else if (!gOffResolved) {
			hcLog("offsets: unresolved, -hcforce keeps the 25G332/25G342 table (experimental)");
		}
		hcLog("offsets: resolved pref 0x%x mig 0x%x pri 0x%x prim 0x%x%s", kPrefOff, kMigOff, kSchedPriOff, kProcPrimary,
		      (kPrefOff == 0x8a0 && kMigOff == 0x8a8 && kSchedPriOff == 0x434 && kProcPrimary == 0x618) ? " (same as table)" : "");
	} else {
		gOffResolved = false;
		hcLog("offsets: table 25G332/25G342 (pref 0x8a0 mig 0x8a8 pri 0x434 prim 0x618)");
	}
	// the masks only act on SMT primaries: E-cores reported as SMT siblings (CpuTopologyRebuild default) defeat them
	for (uint64_t m = gEMask; m; m &= m - 1) {
		void *p = gProcArray[__builtin_ctzll(m)];
		if (p && fld<void *>(p, kProcPrimary) != p) { gState = 6; hcLog("scheduler: E-core cpu %d is an SMT secondary (CpuTopologyRebuild?), not hooked", __builtin_ctzll(m)); return; }
	}
	// SMT topology from CPUID (the kernel may see every HT thread as its own core, hw.physicalcpu == logicalcpu, so
	// processor_primary is useless): in each physical P-core (same gCoreId) the lowest CPU number is the primary.
	if (!checkKernelArgument("-hcsmtoff")) {
		for (uint32_t i = 0; i < 64; i++) {
			if (!((gPMask >> i) & 1) || !gProcArray[i]) continue;
			int prim = -1;
			for (uint32_t j = 0; j < i; j++)
				if (((gPMask >> j) & 1) && gProcArray[j] && gCoreId[j] == gCoreId[i]) { prim = (int)j; break; }
			if (prim < 0) gPPrimMask |= 1ULL << i;
			else { gPSecMask |= 1ULL << i; gSib[i] = (uint8_t)prim; }
		}
		gSmtAware = gPPrimMask != 0 && gPSecMask != 0;
		hcLog("SMT: P-prim 0x%llx P-sec 0x%llx%s", gPPrimMask, gPSecMask, gSmtAware ? "" : " (no HT pairs, off)");
	}
	gChOrg = patcher.routeFunction(fn, reinterpret_cast<mach_vm_address_t>(chHook), true);
	if (patcher.getError() != KernelPatcher::Error::NoError) { gChOrg = 0; gState = 5; patcher.clearError(); hcLog("scheduler: route failed"); return; }
	// strict mode: choose_thread (+0x30) and thread_avoid_processor (+0xf0) of the dualq table; choose_processor (+0x58)
	// pointing at choose_processor_smt confirms the table layout. Both are static and called directly (devirtualized),
	// so the function bodies are routed.
	auto tbl = reinterpret_cast<mach_vm_address_t *>(patcher.solveSymbol(KernelPatcher::KernelID, "_sched_dualq_dispatch")); patcher.clearError();
	if (tbl && tbl[0x58 / 8] == fn) {
		const mach_vm_address_t ct = tbl[0x30 / 8], av = tbl[0xf0 / 8];
		static const uint8_t c1[] {0x4c, 0x8b, 0x47, 0x28, 0x49, 0x8d, 0xb8, 0x10, 0x01, 0x00, 0x00, 0x8b, 0x91, 0x68, 0x02, 0x00, 0x00};
		static const uint8_t c2[] {0x83, 0x7f, 0x18, 0x00};             // cmpl $0,0x18(%rdi)      run_queue.count
		static const uint8_t c3[] {0x48, 0x8b, 0x44, 0xc7, 0x20};       // movq 0x20(%rdi,%rax,8)  run_queue.queues[highq]
		static const uint8_t c4[] {0xc6, 0x41, 0x71, 0x01};             // movb $1,0x71(%rcx)      processor.must_idle
		static const uint8_t a1[] {0x4c, 0x8b, 0xb6, 0xb0, 0x04, 0x00, 0x00};   // movq 0x4b0(%rsi),%r14  thread.bound_processor
		static const uint8_t p1[] {0x8b, 0x46, 0x30};                   // movl 0x30(%rsi),%eax    processor.current_pri
		bool strictRoute = false, strictResolved = false;
		if (ct && av) {
			const bool strictTable = hasBytes(ct, 0x20, c1, sizeof(c1)) && hasBytes(ct, 0x140, c2, sizeof(c2)) && hasBytes(ct, 0x140, c3, sizeof(c3)) &&
			                        hasBytes(ct, 0x140, c4, sizeof(c4)) && hasBytes(av, 0x20, a1, sizeof(a1)) && hasBytes(fn, 0x400, p1, sizeof(p1));
			strictResolved = !strictTable && !checkKernelArgument("-hcnoresolve") && resolveDualqOffsets(ct, av, fn);
			strictRoute = strictTable || strictResolved;
			if (strictResolved) hcLog("offsets: strict resolved pset 0x%x mainrq 0x%x boundrq 0x%x rq 0x%x/0x%x mustidle 0x%x boundproc 0x%x curpri 0x%x",
			                         kProcPset, kPsetMainRq, kProcBoundRq, kRqCount, kRqQueues, kProcMustIdle, kThBoundProc, kProcCurPri);
		}
		if (strictRoute) {
			gCtOrg = patcher.routeFunction(ct, reinterpret_cast<mach_vm_address_t>(ctHook), true);
			if (patcher.getError() == KernelPatcher::Error::NoError) {
				gAvOrg = patcher.routeFunction(av, reinterpret_cast<mach_vm_address_t>(avHook), true);
				if (patcher.getError() == KernelPatcher::Error::NoError) gStrictOk = true;
			}
			patcher.clearError();
		}
	} else patcher.clearError();
	if (!gStrictOk) hcLog("scheduler: strict mode unavailable (table/signature/route)");
	int m = 2;
	if (PE_parse_boot_argn("hcmode", &m, sizeof(m))) gMode = m < 0 ? 0 : m > 4 ? 4 : m;
	if (gMode == 4 && !gStrictOk) gMode = 3;
	int boost = 0;
	if (PE_parse_boot_argn("hcboost", &boost, sizeof(boost)) && boost > 0) gBoostThresh = (uint32_t)(boost > 4096 ? 4096 : boost);
	if (gBoostThresh) hcLog("strict guard: relaxing after %u actions per 100 ms window", gBoostThresh);
	if (checkKernelArgument("-hctput")) gTput = 1;
	gOccTc = thread_call_allocate(occTick, nullptr);
	gState = 1;
	if (gSmtAware) { sysctl_register_oid(&sysctl__debug_hc_smt); sysctl_register_oid(&sysctl__debug_hc_tput); }
	hcLog("scheduler: hooked, mode %d%s%s", gMode, gStrictOk ? ", strict available" : "", gSmtAware ? ", SMT aware" : "");
}

static void hcInstall(KernelPatcher &patcher) {
	sysctl_register_oid(&sysctl__debug_hc_mode); sysctl_register_oid(&sysctl__debug_hc_stat); sysctl_register_oid(&sysctl__debug_hc_log);
	sysctl_register_oid(&sysctl__debug_hc_kver);
	sysctl_register_oid(&sysctl__debug_hc_selftest);
	sysctl_register_oid(&sysctl__debug_hc_boost);
	sysctl_register_oid(&sysctl__debug_hc_hwp);
	sysctl_register_oid(&sysctl__debug_hc_profile);
	sysctl_register_oid(&sysctl__debug_hc_profrep);
	sysctl_register_oid(&sysctl__debug_hc_epb);
	sysctl_register_oid(&sysctl__debug_hc_batpct);
	sysctl_register_oid(&sysctl__debug_hc_epp);
	sysctl_register_oid(&sysctl__debug_hc_telemetry);
	sysctl_register_oid(&sysctl__debug_hc_pl1);
	sysctl_register_oid(&sysctl__debug_hc_pl1_info);
	uint32_t a, b, c, d;
	cpuidx(7, 0, a, b, c, d);
	if (!((d >> 15) & 1)) { gState = 4; hcLog("not a hybrid CPU (CPUID.07H:EDX[15] = 0), nothing to do"); return; }
	auto K = KernelPatcher::KernelID;
	mach_vm_address_t fn = patcher.solveSymbol(K, "_choose_processor_smt"); patcher.clearError();
	gQos = reinterpret_cast<int (*)(void *, int)>(patcher.solveSymbol(K, "_proc_get_effective_thread_policy")); patcher.clearError();
	gProcArray = reinterpret_cast<void **>(patcher.solveSymbol(K, "_processor_array")); patcher.clearError();
	gCpuNumber = reinterpret_cast<int (*)()>(patcher.solveSymbol(K, "_cpu_number")); patcher.clearError();
	auto rdv = reinterpret_cast<void (*)(void (*)(void *), void *)>(patcher.solveSymbol(K, "_mp_rendezvous_no_intrs")); patcher.clearError();
	if (!fn || !gQos || !gProcArray || !gCpuNumber || !rdv) { gState = 2; hcLog("kernel symbols not found"); return; }
	gRdv = rdv;   // the same rendezvous the probe uses, for the per-CPU profile and telemetry passes
	rdv(hcProbe, nullptr);
	for (uint32_t i = 0; i < 64; i++) {
		if (!gProcArray[i]) continue;
		if (fld<uint32_t>(gProcArray[i], kCpuIdOff) != i) { gState = 3; hcLog("processor_array[%u].cpu_id differs: kernel layout unknown", i); return; }
		if (gCoreType[i] == 0x40) gPMask |= 1ULL << i;
		else if (gCoreType[i] == 0x20) gEMask |= 1ULL << i;
	}
	if (!gPMask || !gEMask) { gState = 4; hcLog("CPU types: P 0x%llx E 0x%llx, need both", gPMask, gEMask); return; }
	hcLog("CPUs: P 0x%llx E 0x%llx", gPMask, gEMask);
	// HWP/EPP (plan phase 3): opt-in only. The CPU -> type map used here is the same one the
	// scheduler got from CPUID.1Ah, so an unclassified CPU is skipped instead of guessed.
	char hw[16] {};
	if (PE_parse_boot_argn("hchwp", hw, sizeof(hw))) {
		unsigned pe = 0, ee = 0;
		if (sscanf(hw, "%u,%u", &pe, &ee) == 2 && pe <= 255 && ee <= 255) { gHwpEppP = pe; gHwpEppE = ee; }
		else hcLog("hchwp=%s ignored (want P,E with values 0..255)", hw);
	}
	if (gHwpEppP != 0xffffffff) {
		gHwpEnable = checkKernelArgument("-hchwpenable");
		rdv(hcHwpApply, nullptr);
		snprintf(gHwpRep, sizeof(gHwpRep), "%s epp P %u E %u: applied %u failed %u not-enabled %u no-hwp %u no-epp %u bad-type %u",
		         gHwpEnable ? "hwp enabled" : "hint only", gHwpEppP, gHwpEppE,
		         gHwpApplied, gHwpFailed, gHwpNotEnabled, gHwpNoHwp, gHwpNoEpp, gHwpBadType);
		hcLog("hwp: %s", gHwpRep);
	}
	// Power profiles (plan phase 6): opt-in, behind the same HWP gates as the EPP path above.
	int prof = -1;
	if (PE_parse_boot_argn("hcprofile", &prof, sizeof(prof)) && prof >= 0 && prof < kProfMax) {
		gProfile = prof; gProfileOn = true;
	}
	char th[16] {};
	if (PE_parse_boot_argn("hcthermal", th, sizeof(th))) {
		int hot = 0, cool = 0;
		if (sscanf(th, "%d,%d", &hot, &cool) == 2 && hot > 40 && hot <= 110 && cool > 20 && cool < hot) {
			gThermalHot = hot; gThermalCool = cool;
		} else hcLog("hcthermal=%s ignored (want hot,cool with cool < hot)", th);
	}
	if (gProfileOn) hcApplyProfile();
	schedInstall(patcher, fn);
	perfInstall(patcher);
	labelInstall();
	// power auto-mode: boot-arg hcpower=bat,ac (e.g. hcpower=4,2) enables auto-switching by power source
	char pw[16] {};
	if (PE_parse_boot_argn("hcpower", pw, sizeof(pw))) {
		int pb, pa;
		if (sscanf(pw, "%d,%d", &pb, &pa) == 2 && pb >= 0 && pb <= 4 && pa >= 0 && pa <= 4) {
			gBatMode = pb; gAcMode = pa; gPowerAuto = true;
			hcLog("power auto: bat=%d ac=%d", gBatMode, gAcMode);
		}
	}
	// EPB boot-args (absorbed from IntelSpeedShiftEPP): hcepb=0/1, hcepba=N (AC), hcepbv=N (battery), hcepbbl=N (low), hcbatlow=N (threshold)
	int eb;
	if (PE_parse_boot_argn("hcepb", &eb, sizeof(eb))) gEpbOn = eb != 0;
	if (PE_parse_boot_argn("hcepba", &eb, sizeof(eb)) && eb >= 0 && eb <= 15) gEpbAc = (uint8_t)eb;
	if (PE_parse_boot_argn("hcepbv", &eb, sizeof(eb)) && eb >= 0 && eb <= 15) gEpbBat = (uint8_t)eb;
	if (PE_parse_boot_argn("hcepbbl", &eb, sizeof(eb)) && eb >= 0 && eb <= 15) gEpbBatLow = (uint8_t)eb;
	if (PE_parse_boot_argn("hcbatlow", &eb, sizeof(eb)) && eb >= 0 && eb <= 50) gBatLowThresh = eb;
	int db;
	if (PE_parse_boot_argn("hcdrift", &db, sizeof(db))) gDriftOn = db != 0;
	char p1[24] {};
	if (PE_parse_boot_argn("hcpl1", p1, sizeof(p1))) {
		int b, a;
		if (pl1ParsePair(p1, b, a)) { gPl1Bat = b; gPl1Ac = a; gPl1On = true; hcLog("pl1: auto hcpl1=%s", p1); }
		else hcLog("pl1: bad hcpl1=%s (want B,A: watts, 0 or msr)", p1);
	}
	snprintf(gKver, sizeof(gKver), "Darwin major %d kext %s offsets %s pref 0x%x mig 0x%x pri 0x%x prim 0x%x state %u",
	         static_cast<int>(getKernelVersion()), xStringify(MODULE_VERSION),
	         gOffResolved ? "signature" : "table", kPrefOff, kMigOff, kSchedPriOff, kProcPrimary, gState);
	sysctl_register_oid(&sysctl__debug_hc_power);
	if (gState == 1) {
		auto dict = IOService::serviceMatching("IOPMPowerSource");
		if (dict) {
			gPwrTc = thread_call_allocate(pwrTick, nullptr);
		gWakeTc = thread_call_allocate(hcWakeCallback, nullptr);
			gPwrNotifier = IOService::addMatchingNotification(
				gIOPublishNotification, dict, pwrSourcePublished, nullptr);
			/* The tick drives the battery poll and the thermal step. Without a battery service it is only
			 * started when the thermal step was asked for, so a default install runs no timer it does not need. */
			if (gPwrTc && gThermalHot) thread_call_enter(gPwrTc);
		gDriftTc = thread_call_allocate(hcDriftCallback, nullptr);
		if (gDriftOn && gDriftTc) {
			uint64_t ns = 60ULL * 1000 * 1000 * 1000;
			uint64_t abst;
			nanoseconds_to_absolutetime(ns, &abst);
			thread_call_enter_delayed(gDriftTc, mach_absolute_time() + abst);
			hcLog("drift: timer enabled (60s)");
		}
			dict->release();
		}
	}
}

static const char *bootargOff[] {"-hcoff"};
static const char *bootargDebug[] {"-hcdbg"};
PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion(xStringify(MODULE_VERSION)),
	LiluAPI::AllowNormal,
	bootargOff, arrsize(bootargOff),
	bootargDebug, arrsize(bootargDebug),
	nullptr, 0,
	KernelVersion::Tahoe,
	KernelVersion::Tahoe,
	[]() { lilu.onPatcherLoadForce([](void *, KernelPatcher &patcher) { hcInstall(patcher); }); },
};
