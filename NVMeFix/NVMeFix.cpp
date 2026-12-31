//
// @file NVMeFix.cpp
//
// NVMeFix
//
// Copyright © 2019 acidanthera. All rights reserved.
//
// This program and the accompanying materials
// are licensed and made available under the terms and conditions of the BSD License
// which accompanies this distribution.  The full text of the license may be found at
// http://opensource.org/licenses/bsd-license.php
// THE PROGRAM IS DISTRIBUTED UNDER THE BSD LICENSE ON AN "AS IS" BASIS,
// WITHOUT WARRANTIES OR REPRESENTATIONS OF ANY KIND, EITHER EXPRESS OR IMPLIED.

#include <IOKit/IOService.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/assert.h>
#include <libkern/c++/OSMetaClass.h>

#include <Headers/kern_api.hpp>
#include <Headers/kern_disasm.hpp>
#include <Headers/kern_iokit.hpp>
#include <Headers/hde64.h>
#include <Headers/kern_util.hpp>
#include <Headers/kern_time.hpp>
#include <Headers/plugin_start.hpp>

#include "Log.hpp"
#include "NVMeFixPlugin.hpp"
#include "guard.hpp"
#include "enable_retry.hpp"

static NVMeFixPlugin plugin;

NVMeFixPlugin& NVMeFixPlugin::globalPlugin() {
	return plugin;
}

/**
 * This may be invoked before or after we get IOBSD mount notification, so in the both functions we
 * attempt to solve symbols and handle the controllers.
 */
void NVMeFixPlugin::processKext(void* that, KernelPatcher& patcher, size_t index, mach_vm_address_t,
								size_t) {
	auto plugin = static_cast<NVMeFixPlugin*>(that);
	assert(plugin);

	if (index != plugin->kextInfo.loadIndex)
		return;

	// The guard's callback runs before this one. Without the guard nothing of Apple's driver is touched.
	if (!atomic_load_explicit(&plugin->allowed, memory_order_acquire))
		return;

	DBGLOG(Log::Plugin, "processKext %s", plugin->kextInfo.id);

	if (plugin->solveSymbols(patcher)) {
		atomic_store_explicit(&plugin->solvedSymbols, true, memory_order_release);
		plugin->handleControllers();
	}
}

bool NVMeFixPlugin::solveSymbols(KernelPatcher& kp) {
	auto idx = plugin.kextInfo.loadIndex;
	bool res = true;
	res &= (kextFuncs.IONVMeController.IssueIdentifyCommandNew.solve(kp, idx) ||
			kextFuncs.IONVMeController.IssueIdentifyCommand.solve(kp, idx)) &&
	kextFuncs.IONVMeController.ProcessSyncNVMeRequest.solve(kp, idx) &&
	(kextFuncs.IONVMeController.GetRequestNew.solve(kp, idx) ||
	 kextFuncs.IONVMeController.GetRequest.solve(kp, idx)) &&
	kextFuncs.AppleNVMeRequest.BuildCommandGetFeatures.solve(kp, idx) &&
	kextFuncs.AppleNVMeRequest.BuildCommandSetFeaturesCommon.solve(kp, idx) &&
	kextFuncs.IONVMeController.ReturnRequest.solve(kp, idx) &&
	kextFuncs.AppleNVMeRequest.GetStatus.solve(kp, idx) &&
	kextFuncs.AppleNVMeRequest.GetOpcode.solve(kp, idx) &&
	kextFuncs.AppleNVMeRequest.GenerateIOVMSegments.solve(kp, idx) &&
	kextFuncs.IONVMeController.FilterInterruptRequest.solve(kp, idx);

	/* mov eax, [rdi+0xA8] */
	res &= kextMembers.AppleNVMeRequest.result.fromFunc(kextFuncs.AppleNVMeRequest.GetStatus.fptr,
														 0x8b, 0, 7, 4) &&
	/* movzx eax, byte ptr [rdi+0x10A] */
		kextMembers.AppleNVMeRequest.command.fromFunc(kextFuncs.AppleNVMeRequest.GetOpcode.fptr,
												  0xf, 0, 7) &&
	/* mov [r14+0xC0], r15 (14.0+) or mov [rbx+0xC0], r15 (11.3-13.x) or mov [rbx+0xC0], r12 (<=11.2) */
		(kextFuncs.IONVMeController.IssueIdentifyCommandNew.fptr ?
		kextMembers.AppleNVMeRequest.prpDescriptor.fromFunc(kextFuncs.IONVMeController.IssueIdentifyCommandNew.fptr, 0x89, 7, getKernelVersion() >= KernelVersion::Sonoma ? 14 : 3) :
		 kextMembers.AppleNVMeRequest.prpDescriptor.fromFunc(kextFuncs.IONVMeController.IssueIdentifyCommand.fptr, 0x89, 4, 3));

	/* cmp byte ptr [rdi+269h], 0 */
	kextMembers.IONVMeController.ANS2MSIWorkaround.fromFunc(kextFuncs.IONVMeController.FilterInterruptRequest.fptr,
																0x80, 7, 7, 0, 32);

	/* The controller pointer is the 8-byte field that ends 4 bytes before the result */
	if (res && kextMembers.AppleNVMeRequest.result.offs >= 12 + sizeof(void*))
		kextMembers.AppleNVMeRequest.controller.offs = kextMembers.AppleNVMeRequest.result.offs - 12;
	else
		res = false;

	if (res && !validateRequestLayout()) {
		SYSLOG(Log::Plugin, "Unexpected AppleNVMeRequest layout, NVMeFix disabled");
		requestLayout = LayoutInvalid;
		res = false;
	}

	if (res) {
		// Without the tickle hook only active PM is unavailable; APST still works.
		tickleHooked = PM.solveSymbols(kp);
		solveEnableRetry(kp);
	}
	if (!res)
		SYSLOG(Log::Plugin, "Failed to solve symbols");
	return res;
}

/* Offsets found by disassembly must describe distinct, aligned members of one object */
bool NVMeFixPlugin::validateRequestLayout() {
	auto& m = kextMembers.AppleNVMeRequest;
	struct Range { mach_vm_address_t offs; size_t size, align; } ranges[] {
		// The command may sit in a packed part of the request: only pointers must be aligned.
		{m.result.offs, sizeof(uint32_t), 1},
		{m.controller.offs, sizeof(void*), alignof(void*)},
		{m.command.offs, sizeof(NVMe::nvme_command), 1},
		{m.prpDescriptor.offs, sizeof(void*), alignof(void*)},
	};
	for (size_t i = 0; i < arrsize(ranges); i++) {
		if (!ranges[i].offs || ranges[i].offs % ranges[i].align ||
			ranges[i].offs + ranges[i].size > static_cast<mach_vm_address_t>(MaxMemberOffset))
			return false;
		for (size_t j = 0; j < i; j++)
			if (ranges[i].offs < ranges[j].offs + ranges[j].size && ranges[j].offs < ranges[i].offs + ranges[i].size)
				return false;
	}
	return true;
}

/* The class sizes of the loaded kext bound every member offset. Concurrent checks reach the same result. */
bool NVMeFixPlugin::validateLayout(IOService* controller) {
	auto sizeOf = [](const char* name) -> size_t {
		auto sym = OSSymbol::withCStringNoCopy(name);
		auto meta = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
		if (sym)
			sym->release();
		return meta ? meta->getClassSize() : 0;
	};

	if (__atomic_load_n(&requestLayout, __ATOMIC_ACQUIRE) == LayoutUnchecked) {
		auto& m = kextMembers.AppleNVMeRequest;
		size_t size = sizeOf("AppleNVMeRequest"), base = sizeOf("IODMACommand");
		// Without the class sizes only the checks made while solving symbols apply.
		bool known = size && base;
		bool valid = !known || base < size;
		const mach_vm_address_t ends[] {
			m.result.offs + sizeof(uint32_t), m.controller.offs + sizeof(void*),
			m.command.offs + sizeof(NVMe::nvme_command), m.prpDescriptor.offs + sizeof(void*)
		};
		const mach_vm_address_t starts[] {m.result.offs, m.controller.offs, m.command.offs, m.prpDescriptor.offs};
		// Members of AppleNVMeRequest follow its IODMACommand base and end inside the object.
		for (size_t i = 0; known && valid && i < arrsize(ends); i++)
			valid = starts[i] >= base && ends[i] <= size;
		__atomic_store_n(&requestLayout, static_cast<uint8_t>(valid ? LayoutValid : LayoutInvalid), __ATOMIC_RELEASE);
		if (!valid)
			SYSLOG(Log::Plugin, "AppleNVMeRequest members do not fit its class, NVMe commands disabled");
	}
	if (__atomic_load_n(&controllerLayout, __ATOMIC_ACQUIRE) == LayoutUnchecked) {
		// The ANS2 flag is an IONVMeController member: past IOService, inside IONVMeController.
		size_t size = 0, base = sizeOf("IOService");
		for (auto meta = controller->getMetaClass(); meta && !size; meta = meta->getSuperClass())
			if (!strcmp(meta->getClassName(), "IONVMeController"))
				size = meta->getClassSize();
		auto& flag = kextMembers.IONVMeController.ANS2MSIWorkaround;
		bool valid = flag.has() && (!size || !base || (flag.offs >= base && flag.offs < size));
		__atomic_store_n(&controllerLayout, static_cast<uint8_t>(valid ? LayoutValid : LayoutInvalid), __ATOMIC_RELEASE);
		if (flag.has() && !valid)
			SYSLOG(Log::Plugin, "Unexpected ANS2MSIWorkaround offset, workaround disabled");
	}
	return __atomic_load_n(&requestLayout, __ATOMIC_ACQUIRE) == LayoutValid;
}

/**
 * This handler will be invoked when a media (whole disk or a partition) BSD node becomes registered.
 * We need to do two things now:
 * 1. Discover any undetected NVMe controllers.
 * 2. Try and solve symbols. If the relevant partition for symbol solving is not available, the call
 * will fail and we may succeed at next mount.
 * If we have all the symbols ready, we can proceed working with controllers.
 */
bool NVMeFixPlugin::matchingNotificationHandler(void* that, void* , IOService* service,
												IONotifier* notifier) {
	auto plugin = static_cast<NVMeFixPlugin*>(that);
	assert(plugin);
	assert(service);

	IOLockLock(plugin->lck);

	DBGLOG("nvmef", "matchingNotificationHandler for %s", service->getName());

	auto parent = service->getProvider();

	/* Typical depth is 9 on real setups */
	for (int i = 0; parent && i < controllerSearchDepth; i++) {
//		DBGLOG("nvmef", "Parent %s", parent->getName());

		if (parent->metaCast("IONVMeController")) {
			auto existing = plugin->entryForController(parent);
			if (existing && !parent->isInactive() && IOLockTryLock(existing->lck)) {
				if (existing->retryIdentify) {
					existing->retryIdentify = false;
					existing->processed = false;
				}
				IOLockUnlock(existing->lck);
			}
			if (!existing && !parent->isInactive()) {
				auto entry = new ControllerEntry(parent);
				if (!entry) {
					SYSLOG(Log::Plugin, "Failed to allocate ControllerEntry memory");
					break;
				}
				if (!entry->lck || !plugin->controllers.push_back(entry)) {
					SYSLOG(Log::Plugin, "Failed to insert ControllerEntry memory");
					delete entry;
					break;
				}
				break;
			}
		}

		parent = parent->getProvider();
	}

//	DBGLOG("nvmef", "Discovered %u controllers", plugin->controllers.size());

	IOLockUnlock(plugin->lck);

	if (atomic_load_explicit(&plugin->solvedSymbols, memory_order_acquire))
		plugin->handleControllers();

	return true;
}

void NVMeFixPlugin::handleControllers() {
	for (;;) {
		ControllerEntry* entry = nullptr;
		IOLockLock(lck);
		for (size_t i = 0; i < controllers.size(); ++i) {
			if (!controllers[i]->processed) {
				entry = controllers[i];
				// An unclaimed entry has no PM proxy and is skipped by activityTickle.
				IOLockLock(entry->lck);
				entry->processed = true;
				break;
			}
		}
		IOLockUnlock(lck);
		if (!entry)
			return;

		handleController(*entry);
		releaseEntry(*entry);
	}
}

// Use virtual PCI accessors so OpenCore can link without direct IOPCIFamily imports.
static bool linkPartners(IOService* controller, IOPCIDevice*& ssd, IOPCIDevice*& bridge) {
	auto pciParent = [](IORegistryEntry *entry, const IORegistryPlane *plane) {
		auto parent = entry->getParentEntry(plane);
		return parent ? static_cast<IOPCIDevice *>(parent->metaCast("IOPCIDevice")) : nullptr;
	};
	ssd = pciParent(controller, gIOServicePlane);
	bridge = ssd ? pciParent(ssd, gIODTPlane) : nullptr;
	return bridge != nullptr;
}

static IOPCIAddressSpace configSpace(IOPCIDevice* pci, IOByteCount offset) {
	auto space = pci->space;
	space.es.registerNumExtended = (offset >> 8) & 0xF;
	return space;
}

/**
 * Publish what both ends of the SSD's link support and have switched on. Only reads.
 * nvmef-aspm-supported / nvmef-aspm-enabled: bit 0 L0s, bit 1 L1.
 * nvmef-ltr: bit 0 supported, bit 1 on. nvmef-ltr-max-latency: the longest latency the device may report.
 * nvmef-l1ss-supported / nvmef-l1ss-enabled: bit 0 PCI-PM L1.2, bit 1 PCI-PM L1.1, bit 2 ASPM L1.2, bit 3 ASPM L1.1.
 * nvmef-aer-corrected / nvmef-aer-uncorrected: the link's error bits, which stay set until someone clears them.
 */
void NVMeFixPlugin::reportLinkPM(IOService* controller) {
	IOPCIDevice *ssd, *bridge;
	if (!linkPartners(controller, ssd, bridge))
		return;
	IOPCIDevice *partners[] {bridge, ssd};
	for (auto pci : partners) {
		auto publish = [pci](const char* name, uint32_t value) { pci->setProperty(name, value, 32); };
		// All ones means that nobody answered.
		auto read = [pci](IOByteCount offset, uint32_t& value) {
			value = pci->configRead32(configSpace(pci, offset), offset & 0xFF);
			return value != UINT32_MAX;
		};
		auto extended = [pci](uint64_t id, IOByteCount size) -> IOByteCount {
			IOByteCount offset = 0;
			return pci->extendedFindPCICapability(static_cast<UInt32>(id), &offset) && offset >= 0x100 &&
				offset + size <= 0x1000 ? offset : 0;
		};
		uint32_t value, control;
		UInt8 base = 0;
		if (pci->findPCICapability(kIOPCICapabilityIDPCIExpress, &base) && base >= 0x40 && base + 0x2CU <= 0x100) {
			if (read(base + 0x0C, value) && read(base + 0x10, control)) {
				publish("nvmef-aspm-supported", (value >> 10) & 3);
				publish("nvmef-aspm-enabled", control & 3);
			}
			// L1.2 is only entered when latency reports are on
			if (read(base + 0x24, value) && read(base + 0x28, control))
				publish("nvmef-ltr", (value >> 11 & 1) | (control >> 10 & 1) << 1);
		}
		if (auto ltr = extended(kIOPCIExpressCapabilityIDLatencyTolerenceReporting, 8))
			if (read(ltr + 4, value))
				publish("nvmef-ltr-max-latency", value);
		if (auto l1ss = extended(kIOPCIExpressCapabilityIDL1PMSubstates, 16))
			if (read(l1ss + 4, value) && read(l1ss + 8, control)) {
				// Bit 4 of the capabilities says the substates are supported at all.
				publish("nvmef-l1ss-supported", value & 1U << 4 ? value & 0xF : 0);
				publish("nvmef-l1ss-enabled", control & 0xF);
			}
		if (auto aer = extended(kIOPCIExpressCapabilityIDErrorReporting, 0x18)) {
			if (read(aer + 4, value))
				publish("nvmef-aer-uncorrected", value);
			if (read(aer + 0x10, value))
				publish("nvmef-aer-corrected", value);
		}
	}
}

/* What enable_retry.hpp needs from macOS */
struct EnableOps {
	void* controller;
	IOPCIDevice* pci;
	uint32_t id;
	IOReturn (*enableOnce)(void*, uint64_t&);

	void wait(uint32_t ms) { IOSleep(ms); }
	bool present() { return pci->configRead32(configSpace(pci, 0), 0) == id; }
	uint32_t enable(uint64_t& tookMs) { return static_cast<uint32_t>(enableOnce(controller, tookMs)); }
};

/**
 * macOS starts the controller again after each sleep and after a hibernation restore, tries once, and panics when that
 * fails, because the SSD is built in. A drive that needs a moment longer gets a few more tries here. When the first
 * try works, this adds nothing.
 */
IOReturn NVMeFixPlugin::wrapEnableController(void* controller) {
	auto& plugin = globalPlugin();
	auto once = [](void* controller, uint64_t& tookMs) {
		auto start = getCurrentTimeNs();
		auto ret = globalPlugin().kextFuncs.IONVMeController.EnableController(controller);
		tookMs = (getCurrentTimeNs() - start) / 1000000;
		return ret;
	};
	uint64_t tookMs = 0;
	if (atomic_load_explicit(&plugin.retryController, memory_order_acquire) != reinterpret_cast<uintptr_t>(controller) ||
		atomic_load_explicit(&plugin.closing, memory_order_acquire))
		return once(controller, tookMs);

	auto& funcs = plugin.kextFuncs.IONVMeController;
	bool prevented = funcs.GetPreventPolledIO(controller);
	auto first = once(controller, tookMs);
	if (first == kIOReturnSuccess)
		return first;

	SYSLOG(Log::Plugin, "The SSD did not start: 0x%x after %llu ms, trying again", first, tookMs);
	EnableOps ops {controller, plugin.retryPci, plugin.retryId, once};
	unsigned tries = 0;
	auto last = static_cast<IOReturn>(EnableRetry::run(ops, static_cast<uint32_t>(first), tookMs, tries));
	atomic_fetch_add_explicit(&plugin.enableTries, tries, memory_order_relaxed);
	if (last == kIOReturnSuccess) {
		// The failed try switched polled I/O off, which hibernation needs.
		funcs.SetPreventPolledIO(controller, prevented);
		atomic_fetch_add_explicit(&plugin.enableRecovered, 1, memory_order_relaxed);
	}
	SYSLOG(Log::Plugin, "The SSD %s after %u more tries: 0x%x", last == kIOReturnSuccess ? "started" : "did not start", tries, last);
	return last;
}

/* Find EnableController in IONVMeController's own table and replace it there. Without it only the retry is missing. */
void NVMeFixPlugin::solveEnableRetry(KernelPatcher& kp) {
	auto idx = kextInfo.loadIndex;
	auto& funcs = kextFuncs.IONVMeController;
	static constexpr const char* table = "__ZTV16IONVMeController";
	auto vt = reinterpret_cast<const mach_vm_address_t*>(kp.solveSymbol(idx, table));
	auto enable = kp.solveSymbol(idx, "__ZN16IONVMeController16EnableControllerEv");
	size_t slot = 0;
	if (vt && enable && funcs.GetPreventPolledIO.solve(kp, idx) && funcs.SetPreventPolledIO.solve(kp, idx))
		for (size_t i = 2; i < enableSlots && !slot; i++)
			if (vt[i] == enable)
				slot = i;
	kp.clearError();
	enableHooked = slot && funcs.EnableController.routeVirtual(kp, idx, table, slot, wrapEnableController);
	if (!enableHooked)
		SYSLOG(Log::Plugin, "EnableController not found, no second try at a wake");
}

void NVMeFixPlugin::watchEnable(ControllerEntry& entry, uint32_t vendor, uint32_t device) {
	IOPCIDevice *ssd, *bridge;
	uintptr_t none = 0;
	linkPartners(entry.controller, ssd, bridge);
	if (!enableHooked || !entry.profile || !entry.profile->retryEnable || !ssd || retryPci)
		return;
	ssd->retain(); // for good: this is only done once
	retryPci = ssd;
	retryId = device << 16 | vendor;
	atomic_compare_exchange_strong(&retryController, &none, reinterpret_cast<uintptr_t>(entry.controller));
}

/* The profile's limit for the adapter, unless a property already sets one or no low-power state would be left */
void NVMeFixPlugin::useProfileLimit(ControllerEntry& entry, const NVMe::nvme_id_ctrl* ctrl) {
	if (!entry.profile || entry.limitSet)
		return;
	for (int state = 0; state <= ctrl->npss; state++)
		if (ctrl->psd[state].flags & NVMe::NVME_PS_FLAGS_NON_OP_STATE && ctrl->psd[state].exit_lat <= entry.profile->acLimitUs) {
			entry.ac_latency_us = entry.profile->acLimitUs;
			watchPowerSource();
			return;
		}
}

/**
 * For the start guard. Only a drive with a profile is asked: any other is judged by macOS having started from it.
 * ask: from the guard's own thread, may wait. Otherwise macOS is shutting down and nothing here may.
 */
bool NVMeFixPlugin::ssdAnswers(bool ask) {
	// Apple's driver not found or not known: nothing was changed, so nothing can be wrong
	if (!atomic_load_explicit(&solvedSymbols, memory_order_acquire))
		return true;
	// The first drive with a profile. Its PM object owns the entry, and a reference to it keeps both without the lock:
	// a command of ours may wait for a whole sleep, and the power source notification needs the lock.
	NVMePMProxy* pm = nullptr;
	bool found = false, ready = true;
	IOLockLock(lck);
	for (size_t i = 0; !found && i < controllers.size(); i++) {
		auto entry = controllers[i];
		ready &= entry->processed;
		found = entry->processed && entry->profile;
		if (found && (pm = static_cast<NVMePMProxy*>(__atomic_load_n(&entry->pm, __ATOMIC_ACQUIRE))))
			pm->retain();
	}
	IOLockUnlock(lck);
	if (!found)
		return ready;
	if (!pm)
		return false;

	auto& entry = *pm->entry;
	bool locked = IOLockTryLock(entry.lck);
	for (int n = 0; !locked && ask && n < 500; n++) {
		IOSleep(10);
		locked = IOLockTryLock(entry.lck);
	}
	bool ok = locked;
	if (locked) {
		if (ask && !entry.removed && atomic_load_explicit(&entry.awake, memory_order_acquire)) {
			IOBufferMemoryDescriptor* answer {nullptr};
			// Our own refusal, because macOS shuts down meanwhile, says nothing about the SSD
			ok = identify(entry, answer) == kIOReturnSuccess || atomic_load_explicit(&closing, memory_order_acquire);
			if (answer)
				answer->release();
		}
		releaseEntry(entry);
	}
	pm->release();
	return ok;
}

void NVMeFixPlugin::describe(char* text, size_t size) {
	size_t used = 0;
	auto add = [&](const char* format, auto... args) {
		if (used < size) {
			int n = snprintf(text + used, size - used, format, args...);
			used += n > 0 ? static_cast<size_t>(n) : 0;
		}
	};
	add("on; start %c", Guard::state());
	if (!atomic_load_explicit(&solvedSymbols, memory_order_acquire))
		add("%s", "; Apple's SSD driver not found or not known");
	IOLockLock(lck);
	for (size_t i = 0; i < controllers.size(); i++) {
		auto& entry = *controllers[i];
		if (!entry.processed || !IOLockTryLock(entry.lck)) {
			add("%s", "; busy");
			continue;
		}
		bool awake = atomic_load_explicit(&entry.awake, memory_order_acquire);
		if (awake && !entry.removed)
			reportLinkPM(entry.controller);
		add("; %s", entry.profile ? entry.profile->name : "other SSD");
		if (!entry.identify)
			add("%s", "; left alone");
		else {
			auto ac = atomic_load_explicit(&onAC, memory_order_acquire);
			add("; APST %s, %s", entry.apst == APSTState::Enabled ? "on" : entry.apst == APSTState::Disabled ? "off" : "unknown",
				entry.apstConfirmed ? "confirmed" : "not confirmed");
			add("; wake-up limit %llu us (%s)", entry.appliedLimitUs, ac == 1 ? "adapter" : ac == 0 ? "battery" : "power source unknown");
			add("; sets %u, failed %u; wakes %u", entry.setsConfirmed, entry.setsFailed, entry.wakes);
		}
		releaseEntry(entry);
	}
	IOLockUnlock(lck);
	if (atomic_load_explicit(&retryController, memory_order_acquire))
		add("; second tries at a wake %u, wakes saved %u", atomic_load_explicit(&enableTries, memory_order_relaxed),
			atomic_load_explicit(&enableRecovered, memory_order_relaxed));
	else
		add("%s", "; no second try at a wake");
}

/**
 * macOS tells these clients before it shuts any driver down. After this no command of ours may reach the SSD: Apple's
 * driver tells it to save its state next, and a command after that would never be answered.
 */
IOReturn NVMeFixPlugin::shuttingDown(void* that, void*, UInt32 type, IOService*, void*, vm_size_t) {
	if (type != kIOMessageSystemWillPowerOff && type != kIOMessageSystemWillRestart)
		return kIOReturnUnsupported;
	auto plugin = static_cast<NVMeFixPlugin*>(that);
	if (!atomic_exchange_explicit(&plugin->closing, true, memory_order_acq_rel)) {
		plugin->drain();
		Guard::shutdown();
	}
	return kIOReturnSuccess;
}

/* Wait for commands of ours that are already on their way, two seconds at most */
void NVMeFixPlugin::drain() {
	for (int n = 0; n < 200; n++) {
		bool busy = !IOLockTryLock(lck);
		if (!busy) {
			for (size_t i = 0; !busy && i < controllers.size(); i++) {
				busy = !IOLockTryLock(controllers[i]->lck);
				if (!busy)
					IOLockUnlock(controllers[i]->lck);
			}
			IOLockUnlock(lck);
		}
		if (!busy)
			return;
		IOSleep(10);
	}
	SYSLOG(Log::Plugin, "A command to the SSD is still running at shutdown");
}

void NVMeFixPlugin::handleController(ControllerEntry& entry) {
	assert(entry.controller);

	uint32_t vendor {};
	propertyFromParent(entry.controller, "vendor-id", vendor);
	if (vendor == 0x106b || entry.controller->metaCast("AppleNVMeController")) {
		SYSLOG(Log::Plugin, "Ignoring Apple controller");
		return;
	}

	/* Disassembled offsets are only used once they fit the loaded classes */
	bool layoutValid = validateLayout(entry.controller);

	/**
	 * Force enable ANS2MSIWorkaround.
	 *
	 * We would often get a panic with I/O Read command timeout on VMware and Samsung PM981.
	 * Some investigation showed that CQ head entry phase and CQ phase would mismatch.
	 * This implies there is a race such that CQ head gets updated to point to an entry with inverted
	 * phase.
	 * Since FilterIRQ detects phase mismatch, it does not schedule HandleIRQ at the workloop of NVMe
	 * controller, so a request is never handled and we get a timeout. If Filter and Handle IRQ calls can
	 * possibly race, this may happen because HandleIRQ does not manage to update CQ phase in time before
	 * FilterIRQ phase check is scheduled, observing the old phase. This is the case in situation where
	 * two FilterIRQ calls happen with no HandleIRQ in between where the controller was too slow to
	 * notice INTMS being set.
	 * Normally, IRQ is masked just before HandleIRQ is scheduled in FilterIRQ, and unmasked when
	 * HandleIRQ is done. IONVMeController::ANS2MSIWorkaround forces IRQ to be masked at the very
	 * start of FilterIRQ instead so that FilterIRQ does not race with itself. This seems to eliminate
	 * the timeouts.
	 **/
	if (__atomic_load_n(&controllerLayout, __ATOMIC_ACQUIRE) == LayoutValid) {
		kextMembers.IONVMeController.ANS2MSIWorkaround.get(entry.controller) = 1;
	} else {
		DBGLOG(Log::Plugin, "Ignoring ANS2 workaround patch on newer system");
	}

	/* First get quirks based on PCI device */
	entry.quirks = NVMe::quirksForController(entry.controller);
	uint32_t device {};
	propertyFromParent(entry.controller, "device-id", device);
	entry.profile = driveProfileFor(vendor, device);
	propertyFromParent(entry.controller, "ps-max-latency-us", entry.ps_max_latency_us);
	propertyFromParent(entry.controller, "ps-max-latency-us-ac", entry.ac_latency_us);
	propertyFromParent(entry.controller, "ps-max-latency-us-battery", entry.battery_latency_us);
	if (entry.ac_latency_us != UINT64_MAX || entry.battery_latency_us != UINT64_MAX)
		watchPowerSource();
	entry.limitSet = entry.ps_max_latency_us != defaultLatencyUs || entry.ac_latency_us != UINT64_MAX ||
		entry.battery_latency_us != UINT64_MAX;
	watchEnable(entry, vendor, device);

	if (!layoutValid)
		return;

	IOBufferMemoryDescriptor* identifyDesc {nullptr};

	if (identify(entry, identifyDesc) != kIOReturnSuccess || !identifyDesc) {
		entry.retryIdentify = true;
		SYSLOG(Log::Plugin, "Failed to identify controller");
		return;
	}

	auto ctrl = reinterpret_cast<NVMe::nvme_id_ctrl*>(identifyDesc->getBytesNoCopy());
	if (!ctrl) {
		DBGLOG(Log::Plugin, "Failed to get identify buffer bytes");
		if (identifyDesc)
			identifyDesc->release();
		return;
	}

	entry.identify = identifyDesc;
	if (ctrl->npss >= arrsize(ctrl->psd)) {
		SYSLOG(Log::Plugin, "Invalid NPSS");
		return;
	}

	/* Get additional quirks based on identify data */
	entry.quirks |= NVMe::quirksForController(ctrl->vid, ctrl->mn, ctrl->fr);

	entry.controller->setProperty("quirks", entry.quirks, 8 * sizeof(entry.quirks));

#ifdef DEBUG
	char mn[40];
	lilu_os_memcpy(mn, ctrl->mn, sizeof(mn));
	mn[sizeof(mn) - 1] = '\0';

	DBGLOG(Log::Plugin, "Identified model %s (vid 0x%x)", mn, ctrl->vid);
#endif

	useProfileLimit(entry, ctrl);
	auto state = applyAPST(entry, ctrl);
	if (!PM.init(entry, ctrl, state))
		SYSLOG(Log::PM, "Failed to initialise power management");
}

IOReturn NVMeFixPlugin::identify(ControllerEntry& entry, IOBufferMemoryDescriptor*& desc) {
	IOReturn ret = kIOReturnSuccess;

	uint8_t* data {nullptr};
	bool prepared {false};

	desc = nullptr;
	if (atomic_load_explicit(&closing, memory_order_acquire))
		return kIOReturnOffline;
	desc = IOBufferMemoryDescriptor::withCapacity(sizeof(NVMe::nvme_id_ctrl), kIODirectionIn);

	if (!desc) {
		SYSLOG(Log::Plugin, "Failed to init descriptor");
		ret = kIOReturnNoResources;
		goto fail;
	}
	data = static_cast<uint8_t*>(desc->getBytesNoCopy());
	if (!data) {
		ret = kIOReturnNoResources;
		goto fail;
	}
	memset(data, '\0', desc->getLength());

	ret = desc->prepare();
	if (ret != kIOReturnSuccess) {
		SYSLOG(Log::Plugin, "Failed to prepare descriptor");
		goto fail;
	}
	prepared = true;

	if (kextFuncs.IONVMeController.IssueIdentifyCommandNew.fptr)
		ret = kextFuncs.IONVMeController.IssueIdentifyCommandNew(entry.controller, desc, 0, false);
	else
		ret = kextFuncs.IONVMeController.IssueIdentifyCommand(entry.controller, desc, nullptr, 0);
	if (ret != kIOReturnSuccess) {
		SYSLOG(Log::Plugin, "issueIdentifyCommand failed");
		goto fail;
	}

fail:
	if (prepared)
		desc->complete();
	if (ret != kIOReturnSuccess && desc) {
		desc->release();
		desc = nullptr;
	}
	return ret;
}

IOReturn NVMeFixPlugin::NVMeFeatures(ControllerEntry& entry, unsigned fid, unsigned* dword11,
										IOBufferMemoryDescriptor* desc, uint32_t* res, bool set) {
	auto ret = kIOReturnSuccess;

	if (atomic_load_explicit(&closing, memory_order_acquire))
		return kIOReturnOffline;

	bool prepared {false};

	if (desc) {
		ret = desc->prepare();
		prepared = ret == kIOReturnSuccess;
	}

	if (!desc || prepared) {
		void *req;
		if (kextFuncs.IONVMeController.GetRequestNew.fptr)
			req = kextFuncs.IONVMeController.GetRequestNew(entry.controller, 1, 0); /* Set 0b10 to tickle */
		else
			req = kextFuncs.IONVMeController.GetRequest(entry.controller, 1); /* Set 0b10 to tickle */

		if (!req) {
			DBGLOG(Log::Feature, "IONVMeController::GetRequest failed");
			ret = kIOReturnNoResources;
		} else if (!reinterpret_cast<OSMetaClassBase*>(req)->metaCast("AppleNVMeRequest")) {
			SYSLOG(Log::Feature, "GetRequest returned an unexpected object");
			ret = kIOReturnInternalError;
		} else if (desc)
			ret = reinterpret_cast<IODMACommand*>(req)->setMemoryDescriptor(desc, false);

		if (ret == kIOReturnSuccess) {
			bool dmaPrepared = false;
			if (set)
				kextFuncs.AppleNVMeRequest.BuildCommandSetFeaturesCommon(req, fid);
			else
				kextFuncs.AppleNVMeRequest.BuildCommandGetFeatures(req, fid);

			if (dword11)
				kextMembers.AppleNVMeRequest.command.get(req).features.dword11 = *dword11;
			if (desc) {
				kextMembers.AppleNVMeRequest.prpDescriptor.get(req) = desc;
				ret = reinterpret_cast<IODMACommand*>(req)->prepare(0, desc->getLength());
				dmaPrepared = ret == kIOReturnSuccess;
			}

			if (ret != kIOReturnSuccess)
				DBGLOG(Log::Feature, "Failed to prepare DMA command");
			else {
				if (desc)
					ret = kextFuncs.AppleNVMeRequest.GenerateIOVMSegments(req, 0,
																		  desc->getLength());

				if (ret != kIOReturnSuccess)
					DBGLOG(Log::Feature, "Failed to generate IO VM segments");
				else {
					kextMembers.AppleNVMeRequest.controller.get(req) = entry.controller;

					ret = kextFuncs.IONVMeController.ProcessSyncNVMeRequest(entry.controller,
																			req);
					if (ret != kIOReturnSuccess)
						DBGLOG(Log::Feature, "ProcessSyncNVMeRequest failed");
					else if (res)
						*res = kextMembers.AppleNVMeRequest.result.get(req);
				}
			}
			if (dmaPrepared)
				reinterpret_cast<IODMACommand*>(req)->complete();
		}
		if (req)
			kextFuncs.IONVMeController.ReturnRequest(entry.controller, req);
	} else
		SYSLOG(Log::Feature, "Failed to prepare buffer");

	if (desc && prepared)
		desc->complete();

	return ret;
}

/**
 * The AC/battery latency overrides follow the first IOPMPowerSource. Installed once, when a controller
 * has one of the overrides; the notification may call back synchronously, so no lock is held here.
 */
void NVMeFixPlugin::watchPowerSource() {
	bool expected = false;
	if (!atomic_compare_exchange_strong(&powerSourceWatch, &expected, true))
		return;
	powerSourceNotifier = IOService::addMatchingNotification(gIOFirstPublishNotification,
		IOService::serviceMatching("IOPMPowerSource"), powerSourcePublished, this);
	if (!powerSourceNotifier)
		SYSLOG(Log::Plugin, "Failed to watch the power source, AC/battery latencies unused");
}

bool NVMeFixPlugin::powerSourcePublished(void* that, void*, IOService* service, IONotifier*) {
	auto plugin = static_cast<NVMeFixPlugin*>(that);
	IONotifier* none = nullptr;
	auto notifier = service->registerInterest(gIOGeneralInterest, powerSourceChanged, plugin);
	if (!notifier)
		return true;
	// One power source is enough; a second one keeps no interest.
	if (!__atomic_compare_exchange_n(&plugin->powerSourceInterest, &none, notifier, false,
									 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		notifier->remove();
		return true;
	}
	powerSourceChanged(plugin, nullptr, kIOPMMessageBatteryStatusHasChanged, service, nullptr, 0);
	return true;
}

IOReturn NVMeFixPlugin::powerSourceChanged(void* target, void*, UInt32 type, IOService* provider, void*, vm_size_t) {
	if (type != kIOPMMessageBatteryStatusHasChanged)
		return kIOReturnSuccess;
	auto plugin = static_cast<NVMeFixPlugin*>(target);
	auto property = provider->copyProperty(kIOPMPSExternalConnectedKey);
	auto connected = OSDynamicCast(OSBoolean, property);
	int ac = connected != nullptr ? connected == kOSBooleanTrue : -1;
	if (property)
		property->release();
	if (atomic_exchange_explicit(&plugin->onAC, ac, memory_order_acq_rel) != ac)
		plugin->powerSourceUpdated();
	return kIOReturnSuccess;
}

/* Reconfigure APST with the latency limit of the new power source on each controller's worker */
void NVMeFixPlugin::powerSourceUpdated() {
	IOLockLock(lck);
	for (size_t i = 0; i < controllers.size(); i++) {
		auto entry = controllers[i];
		auto pm = static_cast<NVMePMProxy*>(__atomic_load_n(&entry->pm, __ATOMIC_ACQUIRE));
		if (pm && (entry->ac_latency_us != UINT64_MAX || entry->battery_latency_us != UINT64_MAX))
			pm->scheduleNewLimit(__atomic_load_n(&entry->generation, __ATOMIC_ACQUIRE));
	}
	IOLockUnlock(lck);
}

bool NVMeFixPlugin::terminatedNotificationHandler(void* that, void* , IOService* service,
												IONotifier* notifier) {
	auto plugin = static_cast<NVMeFixPlugin*>(that);
	assert(plugin);
	assert(service && service->metaCast("IONVMeController"));

	auto gone = reinterpret_cast<uintptr_t>(service);
	atomic_compare_exchange_strong(&plugin->retryController, &gone, static_cast<uintptr_t>(0));

	ControllerEntry* entry = nullptr;
	IOLockLock(plugin->lck);
	for (size_t i = 0; i < plugin->controllers.size(); ++i) {
		if (plugin->controllers[i]->controller == service) {
			entry = plugin->controllers[i];
			plugin->controllers.erase(i);
			break;
		}
	}
	IOLockUnlock(plugin->lck);

	if (entry) {
		// Drain setup or a tickle that acquired the entry before removal.
		IOLockLock(entry->lck);
		entry->removed = true;
		plugin->setActivePM(*entry, false);
		auto pm = entry->pm;
		IOLockUnlock(entry->lck);
		if (pm) {
			service->deRegisterInterestedDriver(pm);
			pm->PMstop();
			pm->release();
		} else {
			delete entry;
		}
	}

	return false;
}

/**
 * NOTE: We are in kmod context, not IOService. This works fine as long as we publish our personality
 * in Info.plist to match something in ioreg, but specify a non-existing IOClass so that IOKit attempts
 * to load us anyway. It is otherwise unsafe to use matching notifications from kmod when we have a
 * living IOService.
 */
void NVMeFixPlugin::init() {
	LiluAPI::Error err;

	bool run = Guard::start();
	lilu.onPatcherLoadForce([](void* that, KernelPatcher&) {
		auto plugin = static_cast<NVMeFixPlugin*>(that);
		// Off: the SSD stays with Apple's driver alone, and the status line says why.
		if (!Guard::watch())
			return;
		// Without this the last command before a shutdown could be ours.
		if (!registerPrioritySleepWakeInterest(shuttingDown, plugin)) {
			Guard::giveUp("the shutdown could not be watched");
			return;
		}
		atomic_store_explicit(&plugin->allowed, true, memory_order_release);
	}, this);
	if (!run) {
		SYSLOG(Log::Plugin, "Off in this start: %s", Guard::offReason());
		return;
	}

	if (!(lck = IOLockAlloc())) {
		SYSLOG(Log::Plugin, "Failed to alloc lock");
		goto fail;
	}

	atomic_store_explicit(&solvedSymbols, false, memory_order_relaxed);

	matchingNotifier = IOService::addMatchingNotification(gIOPublishNotification,
							IOService::serviceMatching("IOMediaBSDClient"),
							matchingNotificationHandler,
						    this);
	if (!matchingNotifier) {
		SYSLOG(Log::Plugin, "Failed to register for matching notification");
		goto fail;
	}

	terminationNotifier = IOService::addMatchingNotification(gIOTerminatedNotification,
							IOService::serviceMatching("IONVMeController"),
							terminatedNotificationHandler,
						    this);
	if (!terminationNotifier) {
		SYSLOG(Log::Plugin, "Failed to register for termination notification");
		goto fail;
	}

	DBGLOG(Log::Plugin, "Registered for matching notifications");

	err = lilu.onKextLoad(&kextInfo, 1, NVMeFixPlugin::processKext, this);
	if (err != LiluAPI::Error::NoError) {
		SYSLOG(Log::Plugin, "Failed to register kext load cb");
		goto fail;
	}

	return;
fail:
	// First: the start-up callback above still comes, and must find the driver off
	Guard::giveUp("the driver could not start");
	if (matchingNotifier)
		matchingNotifier->remove();
	if (terminationNotifier)
		terminationNotifier->remove();
	while (controllers.size() > 0) {
		auto entry = controllers[controllers.size() - 1];
		controllers.erase(controllers.size() - 1);
		delete entry;
	}
	controllers.deinit();
	if (lck)
		IOLockFree(lck);
}

void NVMeFixPlugin::deinit() {
	/* This kext is not unloadable */
	panic("nvmef: deinit called");
}

NVMeFixPlugin::ControllerEntry* NVMeFixPlugin::entryForController(IOService* controller) const {
	for (size_t i = 0; i < controllers.size(); i++)
		if (controllers[i]->controller == controller)
			return controllers[i];
	return nullptr;
}

static const char *bootargOff[] {
	"-nvmefoff"
};

static const char *bootargDebug[] {
	"-nvmefdbg"
};

PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion(xStringify(MODULE_VERSION)),
	// Recovery, the installer and Safe Mode always run with Apple's driver alone.
	LiluAPI::AllowNormal,
	bootargOff,
	arrsize(bootargOff),
	bootargDebug,
	arrsize(bootargDebug),
	nullptr,
	0,
	KernelVersion::Mojave,
	KernelVersion::Tahoe,
	[]() {
		NVMeFixPlugin::globalPlugin().init();
	}
};
