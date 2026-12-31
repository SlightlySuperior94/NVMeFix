//
// start_guard.hpp - decides whether this start may use the driver, from what the previous starts left in NVRAM.
//
// The variable nvmefix-guard holds "<state>:<version>". A start that uses the driver writes a "trying" state before anything
// touches the SSD, and "0" once a desktop has stayed up for 3 minutes, or macOS shuts down cleanly, and the SSD still
// answers. A start that finds "trying" knows that the one before never got that far, so it leaves the SSD to Apple's driver
// alone, once. A second failure keeps this driver off, whatever version is installed later, until the variable is deleted
// (sudo nvram -d nvmefix-guard).
// Pure code, tested on the host.
//
#ifndef start_guard_hpp
#define start_guard_hpp

#include <stddef.h>
#include <string.h>

struct GuardStep {
	bool run;       // use the driver in this start
	char write;     // state to store now, 0 = leave the variable alone
	char before;    // what this start goes back to when it ends early but cleanly
};

static inline GuardStep guardNext(const char* value, size_t len, const char* version) {
	char state = '0';
	if (len >= 2 && value[1] == ':') {
		size_t i = 0;
		while (version[i] != '\0' && i + 2 < len && value[i + 2] == version[i]) i++;
		bool same = version[i] == '\0' && (i + 2 == len || value[i + 2] == '\0');
		if (same || value[0] == '4') state = value[0];
	}
	switch (state) {
		case '1': return {false, '2', '2'};      // the first try did not get there: off once
		case '2': return {true, '3', '2'};       // second try
		case '3': return {false, '4', '4'};      // failed again
		case '4': return {false, 0, '4'};        // off until picked again
		default:  return {true, '1', '0'};
	}
}

enum GuardSeen { GuardNothing, GuardScreen, GuardLogin };

/* What a program that starts says about this start. WindowServer also draws the login window, the Dock needs a user. */
static inline GuardSeen guardExec(const char* path, size_t len) {
	static const char server[] = "/WindowServer", dock[] = "/CoreServices/Dock.app/Contents/MacOS/Dock";
	auto ends = [&](const char* tail, size_t n) { return len >= n && !strncmp(path + len - n, tail, n); };
	return ends(dock, sizeof(dock) - 1) ? GuardLogin : ends(server, sizeof(server) - 1) ? GuardScreen : GuardNothing;
}

/* What a finished start says. Called once per start, when the time is up or macOS shuts down cleanly. */
struct GuardFacts {
	bool desktop;       // WindowServer was started, so macOS came up from this SSD
	bool ssdAnswers;    // the driver's own work on the SSD is done and nothing hangs in it
	bool cleanEnd;      // macOS is shutting down in good order
};

/*
 * The state to store, or 0 to leave "trying" stored: the next start then runs without the driver.
 * A clean end without WindowServer (a macOS update restarts like that, several times) says nothing about the driver.
 */
static inline char guardVerdict(const GuardFacts& f, char before) {
	if (f.desktop)
		return f.ssdAnswers ? '0' : 0;
	return f.cleanEnd ? before : 0;
}

#endif /* start_guard_hpp */
