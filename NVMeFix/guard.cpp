//
// guard.cpp - see guard.hpp.
//
#include <sys/types.h>
#include <sys/kauth.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/thread_call.h>
#include <IOKit/IOService.h>
#include <IOKit/IONVRAM.h>
#include <Headers/kern_efi.hpp>
#include <Headers/plugin_start.hpp>

#include "Log.hpp"
#include "NVMeFixPlugin.hpp"
#include "guard.hpp"
#include "start_guard.hpp"

#define GUARD_VAR "nvmefix-guard"

namespace Guard {
static constexpr uint32_t judgeSeconds {180};   // a desktop that has stayed up this long is fine
static thread_call_t judgeCall {}, statusCall {};
static bool armed {};                           // "trying" is stored, the verdict is due
static bool desktop {};
static char before {'0'};
static char current {'0'};
static const char* why {nullptr};
static kauth_listener_t execListener {};

const char* offReason() { return why; }
char state() { return __atomic_load_n(&current, __ATOMIC_RELAXED); }

static void enterAfter(thread_call_t call, uint32_t seconds) {
	if (!call)
		return;
	uint64_t deadline = 0;
	clock_interval_to_deadline(seconds, kSecondScale, &deadline);
	thread_call_enter_delayed(call, deadline);
}

void statusSoon(uint32_t seconds) { enterAfter(statusCall, seconds); }

// The real NVRAM object, retained, or nullptr while it is not there yet.
static IODTNVRAM* nvram() {
	auto options = IORegistryEntry::fromPath("/options", gIODTPlane);
	auto nv = OSDynamicCast(IODTNVRAM, options);
	if (!nv && options)
		options->release();
	return nv;
}

static bool store(char value) {
	auto nv = nvram();
	if (!nv)
		return false;
	char text[24];
	int len = snprintf(text, sizeof(text), "%c:%s", value, xStringify(MODULE_VERSION));
	auto data = OSData::withBytes(text, static_cast<unsigned int>(len));
	// Only IORegistryEntry's own functions are safe on this object: macOS 26's IODTNVRAM has other virtual functions
	// than the SDK's. The second property makes macOS write the first one to the chip now, not some time later.
	bool ok = data && static_cast<IORegistryEntry*>(nv)->setProperty(GUARD_VAR, data);
	auto now = ok ? OSString::withCString(GUARD_VAR) : nullptr;
	if (now)
		static_cast<IORegistryEntry*>(nv)->setProperty("IONVRAM-FORCESYNCNOW-PROPERTY", now);
	OSSafeReleaseNULL(now);
	OSSafeReleaseNULL(data);
	nv->release();
	return ok;
}

static const EFI_GUID appleGuid = {0x7C436110, 0xAB2A, 0x4BBB, {0xA8, 0x80, 0xFE, 0x41, 0x99, 0x5C, 0x9F, 0x82}};

// AppleEFIRuntime takes its own firmware lock, which Lilu doesn't share. It can't start before the resource "ACPI" is there,
// and until then nobody calls the firmware except Lilu's plugins, which share Lilu's lock.
static bool firmwareIsOurs() {
	auto res = IOService::getResourceService();
	return res && !static_cast<IORegistryEntry*>(res)->getProperty("ACPI");
}

static bool storeEarly(char value) {
	if (auto nv = nvram()) {
		nv->release();
		return store(value);
	}
	if (!firmwareIsOurs())
		return false;
	auto rt = EfiRuntimeServices::get(true);
	if (!rt)
		return false;
	char text[24];
	int len = snprintf(text, sizeof(text), "%c:%s", value, xStringify(MODULE_VERSION));
	// 7: non-volatile, boot and runtime access, what macOS itself uses for this GUID.
	auto status = rt->setVariable(u"" GUARD_VAR, &appleGuid, 7, static_cast<uint64_t>(len), text);
	rt->put();
	return status == EFI_SUCCESS;
}

// Reads the variable. False when it cannot be read.
static bool read(char* value, size_t size, size_t& len) {
	// macOS's own object first: the firmware must not be called beside Apple's driver. It is normally not there yet, and
	// it may not be filled yet, so only a value that is found counts.
	if (auto nv = nvram()) {
		auto prop = static_cast<IORegistryEntry*>(nv)->copyProperty(GUARD_VAR);
		nv->release();
		auto data = OSDynamicCast(OSData, prop);
		bool found = data != nullptr;
		if (found) {
			len = data->getLength() <= size ? data->getLength() : 0;
			auto bytes = static_cast<const char*>(data->getBytesNoCopy());
			for (size_t i = 0; i < len; i++)
				value[i] = bytes[i];
		}
		OSSafeReleaseNULL(prop);
		if (found)
			return true;
	}
	if (!firmwareIsOurs())
		return false;
	auto rt = EfiRuntimeServices::get(true);
	if (!rt)
		return false;
	uint32_t attr = 0;
	uint64_t bytes = size;
	auto status = rt->getVariable(u"" GUARD_VAR, &appleGuid, &attr, &bytes, value);
	rt->put();
	len = status == EFI_SUCCESS && bytes <= size ? static_cast<size_t>(bytes) : 0;
	// Low byte 5: longer than anything this kext writes, 14: not there yet. Both mean "no earlier failure".
	return status == EFI_SUCCESS || (status >> 63 && ((status & 0xff) == 5 || (status & 0xff) == 14));
}

static void finish(bool final) {
	if (!__atomic_load_n(&armed, __ATOMIC_ACQUIRE))
		return;
	GuardFacts facts {__atomic_load_n(&desktop, __ATOMIC_ACQUIRE), NVMeFixPlugin::globalPlugin().ssdAnswers(!final), final};
	char verdict = guardVerdict(facts, before);
	// The timer and a shutdown can meet here: only one of them stores a verdict
	if (!__atomic_exchange_n(&armed, false, __ATOMIC_ACQ_REL))
		return;
	bool ok = verdict && store(verdict);
	__atomic_store_n(&current, ok ? verdict : '!', __ATOMIC_RELAXED);
	SYSLOG(Log::Plugin, "start is over, state %c", ok ? verdict : '!');
}

void shutdown() { finish(true); }

void giveUp(const char* reason) {
	why = reason;
	__atomic_store_n(&armed, false, __ATOMIC_RELEASE);
	// "trying" would switch the next start off as well, and this start says nothing about the driver.
	__atomic_store_n(&current, storeEarly(before) ? before : '!', __ATOMIC_RELAXED);
}

// Runs once, 3 minutes after somebody logged in.
static void judgeRun(thread_call_param_t, thread_call_param_t) {
	finish(false);
	statusSoon(1);
	if (execListener) {
		kauth_unlisten_scope(execListener);
		execListener = nullptr;
	}
}

static int onExec(kauth_cred_t, void*, kauth_action_t action, uintptr_t, uintptr_t path, uintptr_t, uintptr_t) {
	if (action == KAUTH_FILEOP_EXEC && path) {
		auto name = reinterpret_cast<const char*>(path);
		auto seen = guardExec(name, strnlen(name, PATH_MAX));
		if (seen != GuardNothing)
			__atomic_store_n(&desktop, true, __ATOMIC_RELEASE);
		// The 3 minutes count from the last time the Dock had to be started
		if (seen == GuardLogin)
			enterAfter(judgeCall, judgeSeconds);
	}
	return KAUTH_RESULT_DEFER;
}

static void statusRun(thread_call_param_t, thread_call_param_t) {
	auto self = ADDPR(selfInstance);
	if (!self)
		return;
	char text[384];
	if (why)
		snprintf(text, sizeof(text), "off: %s", why);
	else
		NVMeFixPlugin::globalPlugin().describe(text, sizeof(text));
	self->setProperty("Status", text);
}

bool start() {
	char value[24] {};
	size_t len = 0;
	if (!read(value, sizeof(value), len)) {
		why = "NVRAM could not be read";
		return false;
	}
	auto step = guardNext(value, len, xStringify(MODULE_VERSION));
	before = step.before;
	if (step.write && !storeEarly(step.write)) {
		why = "NVRAM could not be written";
		return false;
	}
	if (!step.run) {
		why = step.write == '2' ? "the last start with this driver did not finish, on again at the next one" :
			"two starts with this driver did not finish, sudo nvram -d nvmefix-guard turns it on again";
		return false;
	}
	__atomic_store_n(&current, step.write, __ATOMIC_RELAXED);
	return true;
}

bool watch() {
	statusCall = thread_call_allocate(statusRun, nullptr);
	statusSoon(60);
	if (why)
		return false;
	judgeCall = thread_call_allocate(judgeRun, nullptr);
	if (judgeCall)
		execListener = kauth_listen_scope(KAUTH_SCOPE_FILEOP, onExec, nullptr);
	if (!execListener) {
		giveUp("the start could not be watched");
		return false;
	}
	__atomic_store_n(&armed, true, __ATOMIC_RELEASE);
	return true;
}
}
