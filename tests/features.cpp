// The driver's own NVMeFeatures: every way it can fail gives back the request and the buffer, and nothing is sent once
// macOS shuts down. Taken from the NVMeFix fork of amane1234 (tests/check_dma_cleanup.py, BSD).
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <stdatomic.h>
#define DBGLOG(...) ((void)0)
#define SYSLOG(...) ((void)0)
using IOReturn = int;
constexpr int kIOReturnSuccess = 0, kIOReturnNoResources = 1, kIOReturnInternalError = 2, kIOReturnOffline = 3, kIODirectionIn = 1;
enum Stage { Success, Buffer, Acquire, WrongType, Attach, Prepare, Segments, Submit, Closing };
namespace NVMe { using nvme_id_ctrl = uint8_t[256]; }
struct IOBufferMemoryDescriptor {
	Stage failure;
	int active = 0;
	int prepare() { if (failure == Buffer) return 1; ++active; return 0; }
	int getLength() { return 256; }
	uint8_t bytes[256];
	static inline Stage next; static inline IOBufferMemoryDescriptor* made; static inline bool released;
	static IOBufferMemoryDescriptor* withCapacity(size_t size, int) { assert(size == 256); return next == Acquire ? nullptr : made = new IOBufferMemoryDescriptor{next}; }
	void* getBytesNoCopy() { return failure == Attach ? nullptr : bytes; }
	void release() { assert(!active); released = true; }
	void complete() { assert(active-- == 1); }
};
struct OSMetaClassBase {
	bool wrongType = false;
	const void* metaCast(const char* name) const { assert(std::string(name) == "AppleNVMeRequest"); return wrongType ? nullptr : this; }
};
struct IODMACommand : OSMetaClassBase {
	Stage failure;
	int active = 0;
	int setMemoryDescriptor(IOBufferMemoryDescriptor*, bool autoPrepare) { assert(!autoPrepare); return failure == Attach; }
	int prepare(int, int) { if (failure == Prepare) return 1; ++active; return 0; }
	void complete() { assert(active-- == 1); }
};
template <class T> struct Member { T value{}; T& get(void*) { return value; } };
struct Command { struct { unsigned dword11; } features; };
struct NVMeFixPlugin {
	struct ControllerEntry { void* controller = nullptr; };
	atomic_bool closing = false;
	IODMACommand dma{};
	int acquired = 0, returned = 0, sent = 0, asked = 0;
	struct {
		struct {
			struct { bool fptr = true; void* (*call)(void*, int, int); void* operator()(void* c, int n, int f) { return call(c, n, f); } } GetRequestNew;
			void* GetRequest(void*, int) { assert(false); return nullptr; }
			int ProcessSyncNVMeRequest(void* c, void* r) { ++static_cast<NVMeFixPlugin*>(c)->sent; return static_cast<IODMACommand*>(r)->failure == Submit; }
			void ReturnRequest(void* c, void*) { ++static_cast<NVMeFixPlugin*>(c)->returned; }
			struct { bool fptr = true; int operator()(void* c, IOBufferMemoryDescriptor* d, int, bool) { assert(d->active == 1); ++static_cast<NVMeFixPlugin*>(c)->asked; return d->failure == Submit; } } IssueIdentifyCommandNew;
			int IssueIdentifyCommand(void*, IOBufferMemoryDescriptor*, void*, int) { assert(false); return 1; }
		} IONVMeController;
		struct {
			void BuildCommandSetFeaturesCommon(void*, unsigned) {}
			void BuildCommandGetFeatures(void*, unsigned) {}
			int GenerateIOVMSegments(void* r, int, int) { return static_cast<IODMACommand*>(r)->failure == Segments; }
		} AppleNVMeRequest;
	} kextFuncs;
	struct { struct { Member<Command> command; Member<IOBufferMemoryDescriptor*> prpDescriptor; Member<void*> controller; Member<uint32_t> result; } AppleNVMeRequest; } kextMembers;
	IOReturn NVMeFeatures(ControllerEntry&, unsigned, unsigned*, IOBufferMemoryDescriptor*, uint32_t*, bool);
	IOReturn identify(ControllerEntry&, IOBufferMemoryDescriptor*&);
};
#include "features.inc"
int main() {
	for (int f = Success; f <= Closing; ++f) {
		NVMeFixPlugin plugin{};
		plugin.dma.failure = static_cast<Stage>(f);
		plugin.closing = f == Closing;
		IOBufferMemoryDescriptor buffer{static_cast<Stage>(f)};
		NVMeFixPlugin::ControllerEntry entry{&plugin};
		plugin.kextFuncs.IONVMeController.GetRequestNew.call = [](void* controller, int, int) -> void* {
			auto p = static_cast<NVMeFixPlugin*>(controller);
			if (p->dma.failure == Acquire) return nullptr;
			p->dma.wrongType = p->dma.failure == WrongType;
			++p->acquired;
			return &p->dma;
		};
		unsigned word = 1;
		auto status = plugin.NVMeFeatures(entry, 12, &word, &buffer, nullptr, true);
		assert((status == 0) == (f == Success));
		assert(plugin.acquired == (f != Acquire && f != Buffer && f != Closing));
		assert(plugin.acquired == plugin.returned && !plugin.dma.active && !buffer.active);
		assert(plugin.sent == (f == Success || f == Submit));
	}
	for (int f : {Success, Buffer, Acquire, Attach, Submit, Closing}) {   // the same for Identify
		using D = IOBufferMemoryDescriptor;
		NVMeFixPlugin plugin{};
		plugin.closing = f == Closing;
		NVMeFixPlugin::ControllerEntry entry{&plugin};
		D::next = static_cast<Stage>(f); D::made = nullptr; D::released = false;
		D* desc = reinterpret_cast<D*>(1);
		auto status = plugin.identify(entry, desc);
		assert((status == 0) == (f == Success) && desc == (f == Success ? D::made : nullptr));
		assert(plugin.asked == (f == Success || f == Submit) && (D::made != nullptr) == (f != Acquire && f != Closing));
		if (D::made) assert(!D::made->active && D::released == (f != Success));
		delete D::made;
	}
	puts("NVMe commands, every failure: passed");
}
