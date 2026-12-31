//
// enable_retry.hpp - a second chance for IONVMeController::EnableController. Pure code, tested on the host.
//
// Apple's driver starts the controller once at each wake. One bad look at the status register (the fatal bit, or all ones)
// or a time-out ends in a panic, because the SSD is the built-in disk. EnableController is made to be called again: it
// begins by switching the controller off, and at that point the queues are empty and no I/O is waiting in the drive.
//
#ifndef enable_retry_hpp
#define enable_retry_hpp

#include <stddef.h>
#include <stdint.h>

namespace EnableRetry {
/* What IONVMeController::PollRegister returns */
static constexpr uint32_t Success {0};
static constexpr uint32_t ErrTimeout {0xe00002d6};  // the drive did not get ready in the time it asks for itself
static constexpr uint32_t ErrGone {0xe00002d7};     // the register read as all ones
static constexpr uint32_t ErrFatal {0xe00002e9};    // the controller's fatal bit is set

static constexpr uint32_t waitMs[] {50, 100, 250, 500};
/* macOS gives the driver 100 s for the wake: a time-out longer than this leaves no room for a second one */
static constexpr uint64_t maxTimeoutMs {40000};

/*
 * status and tookMs: the first try. Ops: wait(ms), present() (the SSD's PCI configuration space answers),
 * enable(tookMs&). tries counts the extra starts. Returns the last status.
 */
template <typename Ops>
uint32_t run(Ops& ops, uint32_t status, uint64_t tookMs, unsigned& tries) {
	bool timedOut = false;
	tries = 0;
	for (size_t i = 0; i < sizeof(waitMs) / sizeof(waitMs[0]) && status != Success; i++) {
		if (status == ErrTimeout) {
			if (timedOut || tookMs > maxTimeoutMs)
				break;
			timedOut = true;
		} else if (status != ErrGone && status != ErrFatal) {
			break;
		}
		ops.wait(waitMs[i]);
		// Without the link there is nothing to start. It may still come up, so keep waiting.
		if (!ops.present())
			continue;
		tries++;
		status = ops.enable(tookMs);
	}
	return status;
}
}

#endif /* enable_retry_hpp */
