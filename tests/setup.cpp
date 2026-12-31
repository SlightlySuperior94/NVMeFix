// The driver's own init() with each step failing in turn: nothing may touch the lock or arm the start guard afterwards.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <stdatomic.h>
#include <vector>
#define SYSLOG(...) ((void)0)
#define DBGLOG(...) ((void)0)
namespace Log { constexpr const char* Plugin = ""; }
struct IOLock { bool freed = false; };
struct IONotifier { bool removed = false; void remove() { removed = true; } };
struct KernelPatcher {};
int failAt;             // 1 lock, 2 and 3 notifications, 4 Lilu, 5 the shutdown notice, 0 none
IOLock made; IONotifier note[2]; int notes;
IOLock* IOLockAlloc() { return failAt == 1 ? nullptr : &made; }
void IOLockFree(IOLock* l) { l->freed = true; }
int gIOPublishNotification, gIOTerminatedNotification;
struct IOService {
	static int serviceMatching(const char*) { return 0; }
	template <typename... A> static IONotifier* addMatchingNotification(int, A...) {
		return failAt == notes + 2 ? nullptr : &note[notes++]; }
};
namespace LiluAPI { enum class Error { NoError, MemoryError }; }
struct Lilu {
	void (*cb)(void*, KernelPatcher&) {}; void* arg {};
	void onPatcherLoadForce(void (*f)(void*, KernelPatcher&), void* a) { cb = f; arg = a; }
	template <typename... A> LiluAPI::Error onKextLoad(A...) { return failAt == 4 ? LiluAPI::Error::MemoryError : LiluAPI::Error::NoError; }
} lilu;
int kextInfo;
namespace Guard {
bool run, armed; const char* why;
bool start() { return run; }
bool watch() { return armed = !why; }                          // as in guard.cpp
void giveUp(const char* r) { why = r; armed = false; }
const char* offReason() { return why; }
}
struct Entries { std::vector<int*> v; size_t size() { return v.size(); } int* operator[](size_t i) { return v[i]; } void erase(size_t i) { v.erase(v.begin() + i); } void deinit() {} };
struct NVMeFixPlugin {
	IOLock* lck {}; IONotifier *matchingNotifier {}, *terminationNotifier {}; Entries controllers;
	atomic_bool allowed = false, solvedSymbols = false;
	static void processKext(); static void matchingNotificationHandler(); static void terminatedNotificationHandler(); static void shuttingDown();
	void init();
};
void NVMeFixPlugin::processKext() {} void NVMeFixPlugin::matchingNotificationHandler() {} void NVMeFixPlugin::terminatedNotificationHandler() {} void NVMeFixPlugin::shuttingDown() {}
template <typename... A> bool registerPrioritySleepWakeInterest(A...) { return failAt != 5; }
#include "init.inc"
int main() {
	KernelPatcher patcher;
	for (bool run : {true, false})
		for (failAt = 0; failAt < 6; failAt++) {
			lilu = {}; notes = 0; made = {}; note[0] = note[1] = {}; Guard::run = run; Guard::armed = false; Guard::why = run ? nullptr : "off";
			NVMeFixPlugin p; p.init();
			assert(lilu.cb); lilu.cb(lilu.arg, patcher);   // Lilu always calls it, whatever happened before
			bool on = run && !failAt;
			assert(atomic_load(&p.allowed) == on && Guard::armed == on && !!Guard::why == !on);
			assert(!on || (p.lck && !p.lck->freed));
			for (int i = 0; i < notes; i++) assert(note[i].removed == (failAt > 1 && failAt < 5));
		}
	puts("set-up with every step failing: passed");
}
