//
// drive_profile.hpp - what this build does for one family of SSDs beyond plain NVMeFix. Pure data and code, tested on the host.
//
#ifndef drive_profile_hpp
#define drive_profile_hpp

#include <stdint.h>

struct DriveProfile {
	uint16_t vendor, device;
	const char* name;
	/* On the adapter APST uses no state that takes longer than this to wake up from */
	uint64_t acLimitUs;
	/* A state that takes longer than slowExitUs to wake up from is entered after at least this much idle time */
	uint64_t slowExitUs;
	uint32_t slowIdleMs;
	/* Try the controller start again when it fails (wake, hibernation) */
	bool retryEnable;
};

/*
 * Samsung 970 EVO Plus, firmware 2B2QEXM7: PS3 70 mW, 1.2 ms to wake up. PS4 10 mW, 8 ms to wake up. Linux and
 * plain NVMeFix enter PS4 after 0.1 to 0.6 s, so the first read after each short pause takes 8 ms. 60 mW is nothing
 * on the adapter, so PS4 is for the battery, and there only for pauses that last. The other drives with this
 * number (970 EVO, 970 PRO, PM981) have the same controller, and the times come from the drive itself.
 */
static constexpr DriveProfile driveProfiles[] {
	{0x144d, 0xa808, "Samsung 970 family", 5000, 5000, 2000, true},
};

static inline const DriveProfile* driveProfileFor(uint32_t vendor, uint32_t device) {
	for (auto& p : driveProfiles)
		if (p.vendor == vendor && p.device == device)
			return &p;
	return nullptr;
}

#endif /* drive_profile_hpp */
