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
//  -hctput (throughput, off by default; sysctl debug.hc_tput=1/0): foreground takes idle P-primaries, then E-cores, then
//  P HT-siblings, so heavily threaded batch work (compiles, renders) uses every physical core. Needs SMT-aware mode.
//  Writing any value to debug.hc_stat (e.g. sysctl debug.hc_stat=0) zeroes its counters, to measure one workload;
//  N > 0 (e.g. sysctl debug.hc_stat=120) also samples how many P/E cores are busy, every 10 ms for N seconds ("occ").
//  hcpower=bat,ac (e.g. hcpower=4,2): auto-switch mode by power source (battery→4, AC→2).
//  sysctl: debug.hc_mode, debug.hc_stat, debug.hc_perf (0 off, 1 all, 2 not machdep.cpu totals, 3 not hw.physicalcpu; boot-arg hcperf=N), debug.hc_smt (1/0),
//  debug.hc_power ("bat,ac" to enable, "0" to disable), debug.hc_log.
//  hcpl1=bat,ac (e.g. hcpl1=55,157 or hcpl1=0,msr): package PL1 in MCHBAR by power source, also on non-hybrid Intel
//  CPUs; off by default. sysctl debug.hc_pl1 (root), debug.hc_pl1_info. See "package PL1" below.
//
//  Every kernel offset below comes from xnu-12377 and was checked on macOS 26.7.2 (25G332) and 26.7.3 (25G342). Each hook is installed only
//  if the instructions that use those offsets are found byte for byte; otherwise that part stays off (see debug.hc_log).
//  Requires E-cores to be SMT primaries: with CpuTopologyRebuild's default mode (E-cores reported as SMT siblings of the
//  P-cores) the scheduler part disables itself.
#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IONotifier.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread_call.h>
#include <sys/sysctl.h>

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

// ---- kernel layout (xnu-12377, macOS 26.7.2), verified by instruction bytes at install time
static constexpr uint32_t kPrefOff = 0x8a0, kMigOff = 0x8a8;            // pset: preferred / migration bitmask
static constexpr uint32_t kSchedPriOff = 0x434, kThBoundProc = 0x4b0;   // thread: sched_pri, bound_processor
static constexpr uint32_t kProcState = 0x00, kProcPset = 0x28, kProcCurPri = 0x30, kCpuIdOff = 0x48, kProcMustIdle = 0x71;
static constexpr uint32_t kProcBoundRq = 0x268, kProcPrimary = 0x618;   // processor: bound run queue, processor_primary
static constexpr uint32_t kPsetMainRq = 0x110, kRqHighq = 0x00, kRqCount = 0x18, kRqQueues = 0x20;   // run_queue
static constexpr int kQosPolicy = 0x35;     // TASK_POLICY_QOS (policy_internal.h)
static constexpr int kRtPri = 97;           // BASEPRI_RTQUEUES
static constexpr int kStrictMaxPri = 20;    // background/maintenance base priority is 4; above 20 = promoted

static mach_vm_address_t gChOrg = 0, gCtOrg = 0, gAvOrg = 0;
static int (*gQos)(void *thread, int flavor) = nullptr;
static void **gProcArray = nullptr;
static int (*gCpuNumber)() = nullptr;
static volatile int gMode = 2;
static uint64_t gPMask = 0, gEMask = 0;
static uint32_t gState = 0;     // 1 ok, 2 symbols, 3 kernel layout differs, 4 not hybrid / CPU types, 5 route, 6 E not primary
static bool gStrictOk = false;
static uint64_t gSt[9] {};      // bg E/P, fg P/E, utility E/P, refused (mode 4), moved (mode 4; modes 2/3 to an idle E), swapped (mode 4)
static uint64_t gSmtSt[3] {};   // fg: P-prim, P-sec (free sibling), P-sec (contended)
static uint64_t gPPrimMask = 0, gPSecMask = 0;
static uint8_t gSib[64] {};      // HT sibling (same CPUID core id) of each P-secondary
static bool gSmtAware = false;
static volatile int gSmtOn = 1;
static volatile int gTput = 0;   // throughput: bulk foreground spreads across all physical cores (P+E) before HT siblings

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

// ---- hooks
static void *chHook(void *pset, void *processor, void *thread, void *options) {   // choose_processor_smt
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
		// throughput: P-primaries first (preferred), then E-cores (neither preferred nor avoided), and only then P HT
		// siblings (avoided). Heavily threaded batch work (compiles, renders) uses every physical core, since a real
		// E-core beats a P-core HT sibling that shares execution, while a lone thread still gets an idle P-core.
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
	if (r && mode >= 4 && gStrictOk && cls == 1 && qos != 3 && isPCpu(r) && strictBg(thread))
		if (void *e = bestECpu()) { r = e; gSt[8]++; }
	if (r) {
		const uint32_t id = fld<uint32_t>(r, kCpuIdOff);
		const bool isE = id < 64 && ((gEMask >> id) & 1);
		gSt[(cls == 2 ? 2 : qos == 3 ? 4 : 0) + (cls == 2 ? isE : !isE)]++;
		if (cls == 2 && gSmtAware && gSmtOn && !isE && id < 64) {
			if ((gPPrimMask >> id) & 1) gSmtSt[0]++;
			else {
				void *pr = gProcArray[gSib[id]];
				gSmtSt[pr && fld<int>(pr, kProcState) >= 5 ? 2 : 1]++;
			}
		}
	}
	return r;
}
// sched_dualq_choose_thread(processor, priority): thread_select passes only rdi/esi (the original ignores the rest)
static void *ctHook(void *processor, int priority, void *prev, int reason) {
	if (gMode >= 4 && isPCpu(processor) && fld<int>(processor, kProcBoundRq + kRqCount) == 0) {
		uint8_t *rq = fld<uint8_t *>(processor, kProcPset) + kPsetMainRq;
		const int hq = fld<int>(rq, kRqHighq);
		if (fld<int>(rq, kRqCount) > 0 && hq >= priority && hq >= 0 && hq < 128) {
			void *head = fld<void *>(rq, kRqQueues + (uint32_t)hq * 8);   // runq_links is the first field of a thread
			if (head && strictBg(head)) {
				*reinterpret_cast<volatile bool *>((uint8_t *)processor + kProcMustIdle) = true;   // or thread_select spins
				gSt[6]++;
				return nullptr;
			}
		}
	}
	return FunctionCast(ctHook, gCtOrg)(processor, priority, prev, reason);
}
static bool avHook(void *processor, void *thread, int reason) {   // sched_dualq_thread_avoid_processor
	if (FunctionCast(avHook, gAvOrg)(processor, thread, reason)) return true;
	if (gMode < 2 || !isPCpu(processor) || fld<void *>(thread, kThBoundProc) == processor || !strictBg(thread)) return false;
	if (gMode >= 4) { gSt[7]++; return true; }
	for (uint64_t m = gEMask; m; m &= m - 1) {   // modes 2/3: only when an E-core is idle
		void *e = gProcArray[__builtin_ctzll(m)];
		if (e && fld<int>(e, kProcState) == 4) { gSt[7]++; return true; }
	}
	return false;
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

// ---- occupancy sampler: hc_stat's choice counters count scheduler decisions, not time (a thread that stays on an
// E-core makes few choices, one that keeps contending for P-cores makes thousands, and every foreground thread of the
// system counts). Writing N > 0 to debug.hc_stat zeroes the counters and samples every CPU's state every 10 ms for N
// seconds (max 3600), so hc_stat also shows how many cores were busy on average. Off otherwise: no periodic wakeups.
// The CPU running the sampler cannot see what it interrupted and is left out (counted idle), so with every CPU busy
// the averages read up to one logical CPU low.
static thread_call_t gOccTc = nullptr;
static volatile uint64_t gOccEnd = 0;   // mach_absolute_time deadline, 0 = off
static uint64_t gOcc[5] {};             // samples, busy P physical cores, P cores with both HT threads busy, busy E-cores, samples with an idle E while an HT pair is busy
static void occSample() {
	const int self = gCpuNumber();
	auto busy = [self](uint32_t i) {
		void *p = gProcArray[i];
		if (!p || (int)i == self) return false;
		const int st = fld<int>(p, kProcState);
		return st == 5 || st == 6;   // DISPATCHING, RUNNING
	};
	uint64_t pBusy = 0, pBoth = 0, eBusy = 0, eIdle = 0;
	const uint64_t phys = gSmtAware ? gPPrimMask : gPMask;   // without HT pairs every P CPU is its own core
	for (uint64_t m = phys; m; m &= m - 1) {
		const uint32_t i = (uint32_t)__builtin_ctzll(m);
		bool b0 = busy(i), b1 = false;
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
		for (int i = 0; i < 9; i++) gSt[i] = 0;
		for (int i = 0; i < 3; i++) gSmtSt[i] = 0;
		for (int i = 0; i < 5; i++) gOcc[i] = 0;
		if (secs && gOccTc && gState == 1) {
			uint64_t end; clock_interval_to_deadline(secs, kSecondScale, &end);
			gOccEnd = end;
			thread_call_enter(gOccTc);
		}
		return 0;
	}
	char s[512];
	int len = snprintf(s, sizeof(s), "state %u%s%s%s mode %d%s P 0x%llx E 0x%llx | bg E/P %llu/%llu | fg P/E %llu/%llu | utility E/P %llu/%llu | moved %llu | strict refused %llu swapped %llu | smt prim %llu sec-free %llu sec-cont %llu",
	         gState, gStrictOk ? " strict-ok" : "", gSmtAware ? (gSmtOn ? " smt" : " smt-off") : "", gTput ? " tput" : "",
	         gMode, gPowerAuto ? " auto" : "", gPMask, gEMask, gSt[0], gSt[1], gSt[2], gSt[3], gSt[4], gSt[5], gSt[7], gSt[6], gSt[8], gSmtSt[0], gSmtSt[1], gSmtSt[2]);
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
static int logSysctl SYSCTL_HANDLER_ARGS { return sysctl_handle_string(oidp, gLog, 0, req); }
SYSCTL_PROC(_debug, OID_AUTO, hc_log, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, logSysctl, "A", "");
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
static IOService *gPwrSrc = nullptr;
static thread_call_t gPwrTc = nullptr;
static volatile int gLastAC = -1;
static void pwrCheck() {
	if (!gPowerAuto || gState != 1 || !gPwrSrc) return;
	auto conn = OSDynamicCast(OSBoolean, gPwrSrc->getProperty("ExternalConnected"));
	if (!conn) return;
	const int ac = conn->isTrue() ? 1 : 0;
	if (ac == gLastAC) return;
	gLastAC = ac;
	int m = ac ? gAcMode : gBatMode;
	m = m < 0 ? 0 : m > 4 ? 4 : m;
	if (m == 4 && !gStrictOk) m = 3;
	gMode = m;
	hcLog("power %s -> mode %d", ac ? "AC" : "battery", gMode);
}
static void pwrTick(thread_call_param_t, thread_call_param_t) {
	pwrCheck();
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

// ---- package PL1 (long-term power limit) in MCHBAR, per power source. Optional, off unless hcpl1= is given.
// The package power limit lives in two places: MSR 0x610 and the MMIO copy PKG_RAPL_LIMIT (MCHBAR + 0x59A0); the CPU
// uses the lower of the two. Many laptop BIOSes set the MMIO PL1 to the TDP (e.g. 55 W on an i5-13450HX) and leave the
// real limit to the vendor's Windows software (Intel DTT, OEM power tools), which raises it on AC. macOS has none of
// that, so the package stays at the TDP. This writes only the MMIO PL1 (bits 14:0 + enable bit 15), never the MSR, PL2,
// time windows or the lock bit, and never when the BIOS locked the register (bit 63).
//   hcpl1=B,A   watts on battery (B) and on AC (A); 0 = leave the BIOS value; "msr" = copy the MSR 0x610 PL1 (lifts
//               only the MMIO cap, adds no number of its own). E.g. hcpl1=55,157 or hcpl1=0,msr. Without a battery
//               (desktop) the AC value is used.
//   debug.hc_pl1       (root) read: config; write "B,A" (auto), "N" (manual N W until the next "B,A"), "off" (BIOS value
//                      back, stop managing)
//   debug.hc_pl1_info  source, target, MMIO and MSR limits, effective limit, lock, TDP, cTDP levels, writes
// The source is polled every 5 s (the same IOPMPowerSource as hcpower); each round re-applies the target if anything
// changed it (sleep/wake, other software) and counts that as a rewrite.
static constexpr int kPl1Bios = 0, kPl1Msr = -1;
static int gPl1Bat = kPl1Bios, gPl1Ac = kPl1Bios, gPl1Manual = 0;   // manual: W > 0 overrides both while set
static bool gPl1On = false;
static volatile uint32_t *gMch = nullptr;   // MCHBAR + 0x5000, one page
static IOMemoryMap *gMchMap = nullptr;
static uint32_t gPl1Orig = 0, gPl1Unit = 3;   // BIOS value of the MMIO low dword; power unit = 1/2^n W (MSR 0x606)
static int gPl1Src = -1;                       // -1 unknown, 0 battery, 1 AC, 2 no battery (treated as AC)
static uint32_t gPl1St[4] {};                  // writes, rewrites, rounds, mapping failures
static thread_call_t gPl1Tc = nullptr;
static inline uint64_t rdmsr64(uint32_t m) { uint32_t lo, hi; __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m)); return (uint64_t(hi) << 32) | lo; }
static inline uint32_t pwW(uint32_t raw) { return (raw & 0x7FFF) >> gPl1Unit; }   // power field -> whole watts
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
	if (vendor != 0x8086 || !(mb & 1)) { gPl1St[3]++; return nullptr; }   // Intel host bridge, MCHBAR enabled
	// physical address: withAddressRange(pa, ..., kernel_task) would treat it as virtual (panic)
	auto md = IOMemoryDescriptor::withPhysicalAddress((mb & ~0x7FFFULL) + 0x5000, 0x1000, kIODirectionInOut);
	if (!md) { gPl1St[3]++; return nullptr; }
	gMchMap = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache); md->release();
	if (!gMchMap) { gPl1St[3]++; return nullptr; }
	gMch = reinterpret_cast<volatile uint32_t *>(gMchMap->getVirtualAddress());
	gPl1Orig = gMch[0x9A0 / 4];
	gPl1Unit = uint32_t(rdmsr64(0x606) & 0xF);
	hcLog("pl1: MCHBAR 0x%llx, MMIO PL1 %u W (BIOS), MSR PL1 %u W%s", mb & ~0x7FFFULL, pwW(gPl1Orig),
	      pwW(uint32_t(rdmsr64(0x610))), (gMch[0x9A4 / 4] >> 31) ? ", MMIO locked: will not write" : "");
	return gMch;
}
static uint32_t pl1Field(int w) {   // target power field (unit steps); 0 = BIOS value
	if (w == kPl1Msr) { const uint32_t m = uint32_t(rdmsr64(0x610)); return (m & 0x8000) ? (m & 0x7FFF) : 0; }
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
static void pl1Tick(thread_call_param_t, thread_call_param_t) {
	pl1Apply();
	uint64_t dl; clock_interval_to_deadline(5, kSecondScale, &dl); thread_call_enter_delayed(gPl1Tc, dl);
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
	if (gPl1On && !gPl1Tc && (gPl1Tc = thread_call_allocate(pl1Tick, nullptr))) thread_call_enter(gPl1Tc);
	else pl1Apply();
	return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, hc_pl1, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, pl1Sysctl, "A", "");
static int pl1InfoSysctl SYSCTL_HANDLER_ARGS {
	char t[400]; size_t L = 0;
	auto p = mchMap();
	const uint64_t msr = rdmsr64(0x610);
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
	const uint32_t levels = uint32_t(rdmsr64(0xCE) >> 33) & 3;   // MSR_PLATFORM_INFO: number of cTDP levels
	if (levels >= 1) L += (size_t)snprintf(t + L, sizeof(t) - L, " | cTDP L1 %u W", pwW(uint32_t(rdmsr64(0x649))));
	if (levels >= 2) L += (size_t)snprintf(t + L, sizeof(t) - L, " L2 %u W", pwW(uint32_t(rdmsr64(0x64A))));
	snprintf(t + L, sizeof(t) - L, " | writes %u rewrites %u", gPl1St[0], gPl1St[1]);
	return sysctl_handle_string(oidp, t, 0, req);
}
SYSCTL_PROC(_debug, OID_AUTO, hc_pl1_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, pl1InfoSysctl, "A", "");
static void pl1Install() {
	uint32_t a0, b0, c0, d0; cpuidx(0, 0, a0, b0, c0, d0);
	if (b0 != 0x756e6547 || d0 != 0x49656e69 || c0 != 0x6c65746e) return;   // GenuineIntel only (MSRs, MCHBAR layout)
	sysctl_register_oid(&sysctl__debug_hc_pl1); sysctl_register_oid(&sysctl__debug_hc_pl1_info);
	char arg[24] {};
	if (!PE_parse_boot_argn("hcpl1", arg, sizeof(arg))) return;
	int b, a;
	if (!pl1ParsePair(arg, b, a)) { hcLog("pl1: bad hcpl1=%s (want B,A: watts, 0 or msr)", arg); return; }
	gPl1Bat = b; gPl1Ac = a; gPl1On = true;
	hcLog("pl1: auto hcpl1=%s", arg);
	if ((gPl1Tc = thread_call_allocate(pl1Tick, nullptr))) { uint64_t dl; clock_interval_to_deadline(5, kSecondScale, &dl); thread_call_enter_delayed(gPl1Tc, dl); }
}

static bool pwrSourcePublished(void *, void *, IOService *svc, IONotifier *) {
	if (!svc || gPwrSrc) return true;
	svc->retain(); gPwrSrc = svc;
	hcLog("power: watching %s", svc->getName());
	if (gPwrTc) thread_call_enter(gPwrTc);
	if (gPl1Tc) thread_call_enter(gPl1Tc);
	return true;
}

static bool hasBytes(mach_vm_address_t fn, size_t len, const uint8_t *pat, size_t n) {
	auto p = reinterpret_cast<const uint8_t *>(fn);
	for (size_t i = 0; i + n <= len; i++) if (!memcmp(p + i, pat, n)) return true;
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
	if (auto tc = thread_call_allocate(dtLabel, nullptr)) { uint64_t dl; clock_interval_to_deadline(10, kSecondScale, &dl); thread_call_enter_delayed(tc, dl); }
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
	if (!hasBytes(fn, 0x400, pPref, sizeof(pPref)) || !hasBytes(fn, 0x400, pMig, sizeof(pMig)) ||
	    !hasBytes(fn, 0x400, pPri, sizeof(pPri)) || !hasBytes(fn, 0x40, pPrim, sizeof(pPrim))) {
		gState = 3; hcLog("scheduler: choose_processor_smt differs from xnu-12377 / 26.7.2, not hooked"); return;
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
		if (ct && av && hasBytes(ct, 0x20, c1, sizeof(c1)) && hasBytes(ct, 0x140, c2, sizeof(c2)) && hasBytes(ct, 0x140, c3, sizeof(c3)) &&
		    hasBytes(ct, 0x140, c4, sizeof(c4)) && hasBytes(av, 0x20, a1, sizeof(a1)) && hasBytes(fn, 0x400, p1, sizeof(p1))) {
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
	if (checkKernelArgument("-hctput")) gTput = 1;
	gOccTc = thread_call_allocate(occTick, nullptr);
	gState = 1;
	if (gSmtAware) { sysctl_register_oid(&sysctl__debug_hc_smt); sysctl_register_oid(&sysctl__debug_hc_tput); }
	hcLog("scheduler: hooked, mode %d%s%s", gMode, gStrictOk ? ", strict available" : "", gSmtAware ? ", SMT aware" : "");
}

static void hcInstall(KernelPatcher &patcher) {
	sysctl_register_oid(&sysctl__debug_hc_mode); sysctl_register_oid(&sysctl__debug_hc_stat); sysctl_register_oid(&sysctl__debug_hc_log);
	pl1Install();   // independent of the hybrid part: also on non-hybrid Intel CPUs
	if (auto dict = IOService::serviceMatching("IOPMPowerSource")) {   // battery/AC source for hcpower and hcpl1
		gPwrNotifier = IOService::addMatchingNotification(gIOPublishNotification, dict, pwrSourcePublished, nullptr);
		dict->release();
	}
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
	rdv(hcProbe, nullptr);
	for (uint32_t i = 0; i < 64; i++) {
		if (!gProcArray[i]) continue;
		if (fld<uint32_t>(gProcArray[i], kCpuIdOff) != i) { gState = 3; hcLog("processor_array[%u].cpu_id differs: kernel layout unknown", i); return; }
		if (gCoreType[i] == 0x40) gPMask |= 1ULL << i;
		else if (gCoreType[i] == 0x20) gEMask |= 1ULL << i;
	}
	if (!gPMask || !gEMask) { gState = 4; hcLog("CPU types: P 0x%llx E 0x%llx, need both", gPMask, gEMask); return; }
	hcLog("CPUs: P 0x%llx E 0x%llx", gPMask, gEMask);
	schedInstall(patcher, fn);
	perfInstall(patcher);
	// power auto-mode: boot-arg hcpower=bat,ac (e.g. hcpower=4,2) enables auto-switching by power source
	char pw[16] {};
	if (PE_parse_boot_argn("hcpower", pw, sizeof(pw))) {
		int pb, pa;
		if (sscanf(pw, "%d,%d", &pb, &pa) == 2 && pb >= 0 && pb <= 4 && pa >= 0 && pa <= 4) {
			gBatMode = pb; gAcMode = pa; gPowerAuto = true;
			hcLog("power auto: bat=%d ac=%d", gBatMode, gAcMode);
		}
	}
	sysctl_register_oid(&sysctl__debug_hc_power);
	if (gState == 1 && (gPwrTc = thread_call_allocate(pwrTick, nullptr)) && gPwrSrc) thread_call_enter(gPwrTc);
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
