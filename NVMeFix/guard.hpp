//
// guard.hpp - the start guard's side effects: NVRAM, the timer and the status line. Decisions are in start_guard.hpp.
//
#ifndef guard_hpp
#define guard_hpp

namespace Guard {
/* Reads and stores the state, nothing else: this runs while the kext starts. True when this start may use the driver. */
bool start();
/* Everything that watches the start. Runs once Lilu's patcher is up. False when the start cannot be watched. */
bool watch();
/* The caller cannot run after all: off, and this start says nothing about the driver */
void giveUp(const char* reason);
/* Why start() said no, or nullptr */
const char* offReason();
/* '1' or '3' while this start is judged, '0' when it was good, '!' when the next one goes without the driver */
char state();
/* macOS shuts down or restarts cleanly: don't leave "trying" behind when it was up */
void shutdown();
/* Update the status line in ioreg (class NVMeFix, "Status") in this many seconds */
void statusSoon(uint32_t seconds);
}

#endif /* guard_hpp */
