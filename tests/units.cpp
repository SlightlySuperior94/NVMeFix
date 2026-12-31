// Pure decisions: the start guard over many starts, the wake retry, the drive table.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "start_guard.hpp"
#include "enable_retry.hpp"
#include "drive_profile.hpp"

enum End { Desktop, Crash, Update, HungCommand, LoginShutdown };
struct Laptop {
	std::string var;            // NVRAM
	const char* version = "1.1.41";
	bool start(End end) {       // returns whether the driver ran
		auto s = guardNext(var.data(), var.size(), version);
		if (s.write) var = std::string(1, s.write) + ":" + version;
		if (!s.run) return false;
		if (end == Crash) return true;
		GuardFacts f {end != Update, end != HungCommand, end == Update || end == LoginShutdown};
		if (char v = guardVerdict(f, s.before)) var = std::string(1, v) + ":" + version;
		return true;
	}
};

struct Ops {
	std::vector<uint32_t> results;  // what each further start says
	std::vector<bool> link;         // whether the SSD is there at each look
	uint64_t each = 1;
	unsigned starts = 0, looks = 0; uint64_t waited = 0;
	void wait(uint32_t ms) { waited += ms; }
	bool present() { return looks < link.size() ? bool(link[looks++]) : (looks++, true); }
	uint32_t enable(uint64_t& took) { took = each; assert(starts < results.size()); return results[starts++]; }
};

int main() {
	using namespace EnableRetry;
	{ Laptop l; for (int i = 0; i < 5; i++) assert(l.start(Desktop) && l.var == "0:1.1.41"); }
	{   // one bad start: off once, then on again and good
		Laptop l; assert(l.start(Desktop) && l.start(Crash) && !l.start(Desktop) && l.start(Desktop) && l.var == "0:1.1.41"); }
	{   // two bad starts: off for good, also for a later version, until the variable is deleted
		Laptop l; assert(l.start(Crash) && !l.start(Desktop) && l.start(Crash) && !l.start(Desktop) && !l.start(Desktop) && l.var[0] == '4');
		l.version = "1.1.42"; assert(!l.start(Desktop)); l.var.clear(); assert(l.start(Desktop) && l.var == "0:1.1.42"); }
	{   // a new version after one bad start of the old one gets its own chance
		Laptop l; l.start(Crash); l.version = "1.1.42"; assert(l.start(Desktop)); }
	{   // a macOS update restarts several times without a desktop: never a step towards off
		Laptop l; l.start(Desktop); for (int i = 0; i < 6; i++) assert(l.start(Update)); assert(l.start(Desktop) && l.var[0] == '0');
		Laptop m; m.start(Crash); m.start(Desktop); for (int i = 0; i < 3; i++) { assert(m.start(Update) && m.var[0] == '2'); } assert(m.start(Desktop) && m.var[0] == '0'); }
	{ Laptop l; assert(l.start(LoginShutdown) && l.var[0] == '0'); }                    // restarted soon after the login window
	{ Laptop l; assert(l.start(HungCommand) && l.var[0] == '1' && !l.start(Desktop)); }  // a command of ours hangs
	for (std::string bad : {"", "0", "1", ":", "9:1.1.41", "1:1.1.4", "1:1.1.411", "xxxxxxxxxxxxxxxxxxxxxxxx"}) { Laptop l; l.var = bad; assert(l.start(Desktop)); }
	{ Laptop l; l.var = std::string("1:1.1.41\0", 9); assert(!l.start(Desktop)); }      // with the end mark of nvram(8)

	for (char b : {'0', '2'}) {   // every verdict: only a desktop on an SSD that answers clears the way
		assert(guardVerdict({true, true, false}, b) == '0' && guardVerdict({true, true, true}, b) == '0');
		assert(!guardVerdict({true, false, false}, b) && !guardVerdict({true, false, true}, b));
		assert(guardVerdict({false, true, true}, b) == b && !guardVerdict({false, true, false}, b) && !guardVerdict({false, false, false}, b)); }

	auto seen = [](const char* p) { return guardExec(p, strlen(p)); };
	assert(seen("/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer") == GuardScreen);
	assert(seen("/System/Library/CoreServices/Dock.app/Contents/MacOS/Dock") == GuardLogin);
	for (auto p : {"", "Dock", "/sbin/launchd", "/System/Library/CoreServices/Dock.app/Contents/MacOS/Docker", "/System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow"})
		assert(seen(p) == GuardNothing);

	unsigned tries;
	{ Ops o; assert(run(o, Success, 5, tries) == Success && !tries && !o.waited); }
	{ Ops o; o.results = {Success}; assert(run(o, ErrGone, 5, tries) == Success && tries == 1 && o.waited == 50); }
	{ Ops o; o.results = {ErrFatal, ErrGone, Success}; assert(run(o, ErrFatal, 5, tries) == Success && tries == 3 && o.waited == 400); }
	{ Ops o; o.results = {ErrFatal, ErrFatal, ErrFatal, ErrFatal}; assert(run(o, ErrFatal, 5, tries) == ErrFatal && tries == 4 && o.waited == 900); }
	{ Ops o; o.link = {false, false, true}; o.results = {Success}; assert(run(o, ErrGone, 5, tries) == Success && tries == 1 && o.waited == 400); }
	{ Ops o; o.link = {false, false, false, false}; assert(run(o, ErrGone, 5, tries) == ErrGone && !tries && o.waited == 900); }
	{ Ops o; o.each = 30000; o.results = {Success}; assert(run(o, ErrTimeout, 30000, tries) == Success && tries == 1); }
	{ Ops o; o.each = 30000; o.results = {ErrTimeout}; assert(run(o, ErrTimeout, 30000, tries) == ErrTimeout && tries == 1); }   // one time-out more, no third
	{ Ops o; assert(run(o, ErrTimeout, 60000, tries) == ErrTimeout && !tries); }        // no room left in macOS's 100 s
	{ Ops o; assert(run(o, 0xe00002bc, 5, tries) == 0xe00002bc && !tries && !o.waited); }  // anything else is not ours
	// The worst case stays inside macOS's 100 s for a wake
	{ Ops o; o.each = maxTimeoutMs; o.results = {ErrTimeout}; run(o, ErrTimeout, maxTimeoutMs, tries); assert(o.waited + (1 + tries) * maxTimeoutMs < 100000); }
	// A time-out after a fatal bit: each counts for itself, still bounded
	{ Ops o; o.each = 30000; o.results = {ErrTimeout, ErrTimeout}; run(o, ErrFatal, 5, tries); assert(tries == 2 && o.waited + tries * 30000 < 100000); }

	assert(driveProfileFor(0x144d, 0xa808) && driveProfileFor(0x144d, 0xa808)->acLimitUs == 5000);
	assert(!driveProfileFor(0x144d, 0xa804) && !driveProfileFor(0x106b, 0xa808) && !driveProfileFor(0, 0));
	puts("guard, wake retry and drive table: passed");
}
