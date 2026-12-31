// Tests of the driver's own code against a simulated Samsung drive, run on the host by run.py.
// Taken from the NVMeFix fork of amane1234 (tests/power_policy.cpp, BSD) and extended: the drive profile, the shutdown
// safety, the start guard's question and the whole set-up in handleController.
// IOKit and NVMe command doubles. The generated includes contain the production methods.
#include <cassert>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include <stdatomic.h>
using std::atomic_init;
#include <uuid/uuid.h>
#include <map>
#include <functional>
#include <string>
#include <atomic>
#include "nvme.h"
#include "drive_profile.hpp"

#define DBGLOG(...) ((void)0)
#define SYSLOG(...) ((void)0)
using IOReturn = int;
using IOPMPowerFlags = unsigned;
constexpr int kIOReturnSuccess = 0, kIOReturnNoResources = 1, kIODirectionIn = 1, kIODirectionOut = 2;
constexpr int kIOReturnOffline = 3, kIOReturnUnsupported = 4;
constexpr int kIOPMAckImplied = 0, IOPMAckImplied = 0, kIOPMDeviceUsable = 4;
constexpr int kIOPMPowerStateVersion1 = 1, kIOPMPowerOn = 2, kIOPMPreventIdleSleep = 8;
constexpr int kIOPMSuperclassPolicy1 = 1;
struct IOPMPowerState {
    unsigned version, capabilityFlags, outputPowerCharacter, inputPowerRequirement, unused[8];
};
struct IONotifier { void remove() {} };
using UInt32 = uint32_t;
using vm_size_t = unsigned long;
constexpr UInt32 kIOMessageSystemWillPowerOff = 0xe0000250, kIOMessageSystemWillRestart = 0xe0000310, kIOMessageSystemWillSleep = 0xe0000280;
constexpr UInt32 kIOPMMessageBatteryStatusHasChanged = 0xe0024100;
#define kIOPMPSExternalConnectedKey "ExternalConnected"
unsigned slept = 0;
void IOSleep(unsigned ms) { slept += ms; std::this_thread::sleep_for(std::chrono::microseconds(200)); }
namespace Guard {
std::atomic<unsigned> status{0}, shutdowns{0};
void statusSoon(uint32_t) { ++status; }
void shutdown() { ++shutdowns; }
char state() { return '1'; }
}
namespace Log { constexpr const char *Plugin = "", *APST = "", *PM = "", *Feature = ""; }
struct KernelPatcher {};

// Thread calls run only when the test drains them, so each deferral can be checked.
using thread_call_param_t = void*;
struct thread_call {
    void (*fn)(void*, void*);
    void* param;
    bool pending = false;
    uint64_t deadline = 0;
};
using thread_call_t = thread_call*;
std::vector<thread_call*> threadCalls;
constexpr uint32_t kMillisecondScale = 1000000;
thread_call_t thread_call_allocate(void (*fn)(void*, void*), void* param) {
    threadCalls.push_back(new thread_call{fn, param});
    return threadCalls.back();
}
bool thread_call_enter(thread_call_t call) {
    bool was = call->pending;
    call->pending = true;
    call->deadline = 0;
    return was;
}
bool thread_call_enter_delayed(thread_call_t call, uint64_t deadline) {
    bool was = call->pending;
    call->pending = true;
    call->deadline = deadline;
    return was;
}
bool thread_call_free(thread_call_t call) {
    assert(!call->pending);
    for (size_t i = 0; i < threadCalls.size(); ++i)
        if (threadCalls[i] == call) threadCalls.erase(threadCalls.begin() + i);
    delete call;
    return true;
}
void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t* deadline) {
    *deadline = uint64_t(interval) * scale;
}
// Run the calls pending now once; calls they schedule again wait for the next round.
bool runPending() {
    std::vector<thread_call*> due;
    for (auto call : threadCalls)
        if (call->pending) due.push_back(call);
    for (auto call : due) {
        call->pending = false;
        call->fn(call->param, nullptr); // May free calls later in the list: each is run before its free.
    }
    return !due.empty();
}
void drainPending() { while (runPending()) {} }
bool rootAvailable = true;
namespace NVMe {
enum nvme_quirks { NVME_QUIRK_NONE = 0, NVME_QUIRK_NO_APST = 16, NVME_QUIRK_NO_DEEPEST_PS = 32 };
struct IOServiceTag;
}

struct IOLock {
    std::mutex mutex;
    unsigned acquisitions = 0;
};
IOLock* IOLockAlloc() { return new IOLock; }
void IOLockFree(IOLock* lock) { delete lock; }
void IOLockLock(IOLock* lock) { lock->mutex.lock(); ++lock->acquisitions; }
bool IOLockTryLock(IOLock* lock) { return lock->mutex.try_lock(); }
void IOLockUnlock(IOLock* lock) { lock->mutex.unlock(); }

struct IOBufferMemoryDescriptor {
    std::vector<uint8_t> bytes;
    static auto withCapacity(size_t size, int) {
        return new IOBufferMemoryDescriptor{std::vector<uint8_t>(size)};
    }
    size_t getLength() const { return bytes.size(); }
    void* getBytesNoCopy() { return bytes.data(); }
    void release() { delete this; }
};

struct IOService {
    std::atomic<unsigned> references{1};
    unsigned registrations = 0, tickles = 0, timer = 0;
    int published = -1, driverRequest = 0, deviceRequest = 0;
    bool subscribed = false, enabled = false, rejectSet = false, rejectGet = false;
    bool rejectPS = false, rejectTimer = false, corruptReadback = false, requested = false;
    unsigned sets = 0, gets = 0, manualPS = 0, manualSets = 0, failSets = 0, acks = 0, resetGeneration = 0;
    alignas(uint64_t) NVMe::nvme_feat_auto_pst table{};
    virtual ~IOService() = default;
    virtual void free() { delete this; }
    void release() { if (--references == 0) free(); }
    void retain() { ++references; }
    void setProperty(const char* key, bool value) {
        if (!strcmp(key, "apst")) published = value;
        else { assert(!strcmp(key, "apst-requested")); requested = value; }
    }
    std::map<std::string, uint64_t> parent;       // the PCI device's properties
    bool rejectIdentify = false;
    std::atomic<bool> shutDown{false};
    std::function<void()> onSet;
    std::vector<uint8_t> idPage = std::vector<uint8_t>(4096);
    unsigned identifies = 0;
    std::atomic<bool> hang{false};                 // commands wait, as in Apple's GetRequest while the queue is frozen
    std::atomic<unsigned> waiting{0};
    const char* metaClass = "IONVMeController";
    void setProperty(const char* key, unsigned value, unsigned) {
        if (!strcmp(key, "quirks")) return;
        assert(!strcmp(key, "reset-generation"));
        resetGeneration = value;
    }
    void removeProperty(const char* key) { assert(!strcmp(key, "apst")); published = -1; }
    void acknowledgeSetPowerState() { ++acks; }
    bool init() { return true; }
    void PMinit() {}
    void PMstop() {}
    void joinPMtree(IOService*) {}
    static IOService* getPMRootDomain() { static IOService root; return rootAvailable ? &root : nullptr; }
    void registerInterestedDriver(IOService*) { subscribed = true; }
    void deRegisterInterestedDriver(IOService*) { subscribed = false; }
    bool metaCast(const char* name) { return !strcmp(name, metaClass); }
    int registerPowerDriver(IOService*, IOPMPowerState*, size_t) {
        ++registrations;
        assert(registrations == 1);
        return 0;
    }
    int makeUsable() { deviceRequest = 3; return 0; }
    int changePowerStateTo(unsigned state) { driverRequest = state; return 0; }
    int changePowerStateToPriv(unsigned state) { deviceRequest = state; return 0; }
    int setIdleTimerPeriod(unsigned period) {
        if (rejectTimer && period) return kIOReturnNoResources;
        timer = period;
        return 0;
    }
    void activityTickle(unsigned long type, unsigned long state) {
        assert(type == kIOPMSuperclassPolicy1 && state == 3);
        ++tickles;
    }
};

struct NVMeFixPlugin {
#include "entry.inc"
    struct Registry : std::vector<ControllerEntry*> {
        void erase(size_t i) { std::vector<ControllerEntry*>::erase(begin() + i); }
    } controllers;
    IOLock registryLock, *lck = &registryLock;
    atomic_uint activePMControllers = 0;
    bool tickleHooked = true;
    atomic_int onAC = -1;
    atomic_bool solvedSymbols = true, closing = false, powerSourceWatch = false;
    atomic_uintptr_t retryController = 0;
    atomic_uint enableTries = 0, enableRecovered = 0;
    unsigned lateCommands = 0, watches = 0, reports = 0;
    bool layoutOk = true;
    enum Layout : uint8_t { LayoutUnchecked, LayoutValid, LayoutInvalid };
    uint8_t controllerLayout = LayoutInvalid;
    struct { struct { struct { uint8_t v; uint8_t& get(void*) { return v; } } ANS2MSIWorkaround; } IONVMeController; } kextMembers;
    static constexpr uint64_t minIdleTimeMs_ = 100;
    bool validateLayout(IOService*) { return layoutOk; }
    void watchPowerSource() { if (!atomic_exchange(&powerSourceWatch, true)) ++watches; }
    void watchEnable(ControllerEntry& e, uint32_t v, uint32_t d) { if (e.profile) { assert(v == 0x144d && d == 0xa808); atomic_store(&retryController, reinterpret_cast<uintptr_t>(e.controller)); } }
    void reportLinkPM(IOService*) { ++reports; }
    void powerSourceUpdated();
    void setPower(int ac) { if (atomic_exchange(&onAC, ac) != ac) powerSourceUpdated(); }
    bool ssdAnswers(bool);
    void describe(char*, size_t);
    void useProfileLimit(ControllerEntry&, const NVMe::nvme_id_ctrl*);
    void handleController(ControllerEntry&);
    static IOReturn shuttingDown(void*, void*, UInt32, IOService*, void*, vm_size_t);
    void drain();
    IOReturn identify(ControllerEntry& entry, IOBufferMemoryDescriptor*& desc) {
        auto& drive = *entry.controller;
        desc = nullptr;
        if (atomic_load(&closing)) return kIOReturnOffline;
        wait(drive);
        ++drive.identifies;
        if (drive.rejectIdentify) return kIOReturnNoResources;
        desc = IOBufferMemoryDescriptor::withCapacity(sizeof(NVMe::nvme_id_ctrl), kIODirectionIn);
        memcpy(desc->getBytesNoCopy(), drive.idPage.data(), sizeof(NVMe::nvme_id_ctrl));
        return 0;
    }
    void wait(IOService& drive) {
        ++drive.waiting;
        while (drive.hang) std::this_thread::yield();
        --drive.waiting;
        if (drive.shutDown) ++lateCommands;        // a command after the drive was told to shut down
    }
    struct {
        struct {
            unsigned calls = 0;
            bool activityTickle(void* controller, unsigned long type, unsigned long state) {
                assert(controller && type == 7 && state == 2);
                ++calls;
                return false;
            }
        } IONVMeController;
    } kextFuncs;
    static NVMeFixPlugin& globalPlugin() { static NVMeFixPlugin plugin; return plugin; }
    void setActivePM(ControllerEntry&, bool);
    void releaseEntry(ControllerEntry&);
    uint64_t latencyLimit(const ControllerEntry&) const;
    bool apstAllowed(const ControllerEntry&) const;
    APSTState applyAPST(ControllerEntry&, const NVMe::nvme_id_ctrl*);
    IOReturn configureAPST(ControllerEntry&, const NVMe::nvme_id_ctrl*, bool&, IOBufferMemoryDescriptor*);
    IOReturn verifyAPST(ControllerEntry&, const NVMe::nvme_id_ctrl*, const IOBufferMemoryDescriptor*, bool&, bool&);
    IOReturn APSTenabled(ControllerEntry&, bool&);
    IOReturn dumpAPST(ControllerEntry&, int);
    ControllerEntry* entryForController(IOService*) const;
    static bool terminatedNotificationHandler(void*, void*, IOService*, IONotifier*);
#include "pm.inc"
    NVMeFixPlugin() : PM(*this) {}

    IOReturn NVMeFeatures(ControllerEntry& entry, unsigned fid, unsigned* word,
                         IOBufferMemoryDescriptor* buffer, uint32_t* result, bool set) {
        if (atomic_load(&closing)) return kIOReturnOffline;   // as in the real one, see features.cpp
        auto& drive = *entry.controller;
        wait(drive);
        if (fid == NVMe::NVME_FEAT_POWER_MGMT) {
            if (set) {
                ++drive.manualSets;
                if (drive.rejectPS) return kIOReturnNoResources;
                drive.manualPS = *word;
            } else *result = drive.manualPS;
            return 0;
        }
        assert(fid == NVMe::NVME_FEAT_AUTO_PST && buffer->getLength() == sizeof(drive.table));
        if (set) {
            ++drive.sets;
            if (drive.onSet) drive.onSet();
            if (drive.failSets) { --drive.failSets; return kIOReturnNoResources; }
            if (drive.rejectSet) return kIOReturnNoResources;
            drive.enabled = *word != 0;
            memcpy(&drive.table, buffer->getBytesNoCopy(), sizeof(drive.table));
        } else {
            ++drive.gets;
            if (drive.rejectGet) return kIOReturnNoResources;
            if (result) *result = drive.enabled | 0x10; // Only APSTE indicates enabled.
            memcpy(buffer->getBytesNoCopy(), &drive.table, sizeof(drive.table));
            if (drive.corruptReadback) // The controller reports a different table than it accepted.
                static_cast<NVMe::nvme_feat_auto_pst*>(buffer->getBytesNoCopy())->entries[0] ^= 1U << 8;
        }
        return 0;
    }
};

struct NVMePMProxy : IOService {
    NVMeFixPlugin::ControllerEntry* entry = nullptr;
    IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService*);
    IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService*);
    IOReturn setPowerState(unsigned long, IOService*);
    void free() override;
    bool initWork();
    bool scheduleAck(unsigned long);
    bool scheduleRetry(uint32_t, uint32_t);
    bool scheduleNewLimit(uint32_t);
    void applyPowerState(unsigned long);
    thread_call_t ackCall = nullptr, retryCall = nullptr;
    unsigned long pendingOrdinal = 0;
    uint32_t retryGeneration = 0;
    bool newLimit = false;
    static void ackWork(thread_call_param_t, thread_call_param_t);
    static void retryWork(thread_call_param_t, thread_call_param_t);
};
template <typename T> bool propertyFromParent(IOService* c, const char* name, T& prop) {
    auto it = c->parent.find(name);
    if (it != c->parent.end()) prop = static_cast<T>(it->second);
    return true;
}
namespace NVMe {
nvme_quirks quirksForController(IOService*) { return NVME_QUIRK_NONE; }
nvme_quirks quirksForController(uint16_t, const char*, const char*) { return NVME_QUIRK_NONE; }
nvme_quirks& operator|=(nvme_quirks& a, nvme_quirks b) { return a = nvme_quirks(a | b); }
}
template <typename T, size_t N> constexpr size_t arrsize(const T (&)[N]) { return N; }
void lilu_os_memcpy(void* d, const void* s, size_t n) { memcpy(d, s, n); }
#include "methods.inc"

struct Drive : IOService {
    NVMeFixPlugin& plugin = NVMeFixPlugin::globalPlugin();
    NVMeFixPlugin::ControllerEntry& entry = *new NVMeFixPlugin::ControllerEntry(this);
    NVMe::nvme_id_ctrl* id;
    Drive() {
        entry.identify = IOBufferMemoryDescriptor::withCapacity(sizeof(*id), kIODirectionIn);
        id = static_cast<NVMe::nvme_id_ctrl*>(entry.identify->getBytesNoCopy());
        id->apsta = 1;
        id->npss = 5;
        unsigned exit[] = {2500, 6000, 25000}, enter[] = {1500, 10000, 176000};
        for (int i = 0; i < 3; ++i) {
            auto& ps = id->psd[i+3];
            ps.flags = NVMe::NVME_PS_FLAGS_NON_OP_STATE;
            ps.exit_lat = exit[i];
            ps.entry_lat = enter[i];
        }
        entry.processed = true;
        plugin.controllers.push_back(&entry);
    }
    ~Drive() {
        plugin.terminatedNotificationHandler(&plugin, nullptr, this, nullptr);
        drainPending(); // Work still queued for the removed drive releases the proxy.
        assert(references == 1 && !subscribed);
    }
    bool retryPending() { return proxy()->retryCall->pending; }
    uint64_t retryDelay() { return proxy()->retryCall->deadline / kMillisecondScale; }
    void start() { assert(plugin.PM.init(entry, id, plugin.applyAPST(entry, id))); }
    NVMePMProxy* proxy() { return static_cast<NVMePMProxy*>(entry.pm); }
    void wake() { assert(subscribed); proxy()->powerStateDidChangeTo(kIOPMDeviceUsable, 2, this); }
    void tickle() {
        auto& calls = plugin.kextFuncs.IONVMeController.calls;
        auto before = calls;
        assert(!plugin.PM.activityTickle(this, 7, 2) && calls == before + 1);
    }
};

struct Samsung : IOService {
    NVMeFixPlugin& plugin = NVMeFixPlugin::globalPlugin();
    NVMeFixPlugin::ControllerEntry& entry = *new NVMeFixPlugin::ControllerEntry(this);
    explicit Samsung(uint32_t device = 0xa808) {
        parent["vendor-id"] = 0x144d;
        parent["device-id"] = device;
        auto id = reinterpret_cast<NVMe::nvme_id_ctrl*>(idPage.data());
        id->apsta = 1;
        id->npss = 4;
        for (int i = 3; i < 5; ++i) {
            id->psd[i].flags = NVMe::NVME_PS_FLAGS_NON_OP_STATE;
            id->psd[i].entry_lat = i == 3 ? 210 : 2000;
            id->psd[i].exit_lat = i == 3 ? 1200 : 8000;
        }
        entry.processed = true;
        plugin.controllers.push_back(&entry);
    }
    ~Samsung() {
        plugin.terminatedNotificationHandler(&plugin, nullptr, this, nullptr);
        drainPending();
        assert(references == 1 && !subscribed);
        atomic_store(&plugin.powerSourceWatch, false);
        plugin.watches = 0;
    }
    void setUp() { IOLockLock(entry.lck); plugin.handleController(entry); plugin.releaseEntry(entry); }
    NVMePMProxy* proxy() { return static_cast<NVMePMProxy*>(entry.pm); }
    bool retryPending() { return proxy()->retryCall->pending; }
    void sleep() { proxy()->powerStateWillChangeTo(0, 0, this); proxy()->powerStateDidChangeTo(0, 0, this); }
    void wake() { proxy()->powerStateWillChangeTo(kIOPMDeviceUsable, 2, this); proxy()->powerStateDidChangeTo(kIOPMDeviceUsable, 2, this); }
    uint64_t at(int i) { return table.entries[i]; }
    std::string status() { char t[384]; plugin.describe(t, sizeof(t)); return t; }
};
constexpr uint64_t toPS3 = 100U << 8 | 3U << 3, toPS4 = 2000U << 8 | 4U << 3;

void samsungTests(NVMeFixPlugin& plugin) {
    {   // The power source is not known yet when the SSD is set up: battery rules, then the adapter's as soon as it is known
        atomic_store(&plugin.onAC, -1);
        Samsung ssd;
        ssd.setUp();
        assert(plugin.watches == 1 && ssd.subscribed && ssd.entry.apstConfirmed && !ssd.entry.activePM && ssd.identifies == 1);
        assert(ssd.at(0) == toPS3 && ssd.at(2) == toPS3 && ssd.at(3) == toPS4 && !ssd.at(4));
        assert(atomic_load(&plugin.retryController) == reinterpret_cast<uintptr_t>(static_cast<IOService*>(&ssd)));
        plugin.setPower(1);
        assert(ssd.retryPending());
        runPending();
        assert(ssd.at(0) == toPS3 && ssd.at(2) == toPS3 && !ssd.at(3) && !ssd.at(4) && ssd.enabled && ssd.entry.appliedLimitUs == 5000);
        plugin.setPower(0);
        runPending();
        assert(ssd.at(3) == toPS4 && ssd.entry.appliedLimitUs == 100000);
        plugin.setPower(0);            // the same again: nothing to do
        assert(!ssd.retryPending());
        assert(ssd.status() == "on; start 1; Samsung 970 family; APST on, confirmed; wake-up limit 100000 us (battery); sets 3, failed 0; wakes 0; second tries at a wake 0, wakes saved 0");
        assert(ssd.published == 1 && ssd.requested && plugin.reports == 1);

        // Plugged in while asleep: no command to the sleeping SSD, and the wake uses the new limit
        ssd.sleep();
        auto sets = ssd.sets, gets = ssd.gets;
        plugin.setPower(1);
        runPending();
        assert(ssd.sets == sets && ssd.gets == gets);
        assert(ssd.status().find("APST on") != std::string::npos && plugin.reports == 1);   // no register reads while asleep
        ssd.enabled = false; memset(&ssd.table, 0, sizeof(ssd.table));                       // it lost its settings
        ssd.wake();
        assert(ssd.enabled && ssd.at(0) == toPS3 && !ssd.at(3) && ssd.entry.wakes == 1 && ssd.entry.apstConfirmed);
        drainPending();

        // The first commands after a wake fail: confirmed one second later
        ssd.sleep();
        ssd.failSets = 2;
        ssd.wake();
        assert(!ssd.entry.apstConfirmed && ssd.retryPending());
        assert(ssd.status().find("not confirmed") != std::string::npos);
        runPending();
        assert(ssd.entry.apstConfirmed && !ssd.retryPending() && ssd.entry.setsFailed == 1);

        // A retry that is due while the machine sleeps does nothing, and the wake starts afresh
        ssd.failSets = 2;
        ssd.sleep(); ssd.wake();
        assert(ssd.retryPending());
        ssd.sleep();
        sets = ssd.sets;
        runPending();
        assert(ssd.sets == sets);
        ssd.wake();
        assert(ssd.entry.apstConfirmed);
        assert(plugin.ssdAnswers(true) && plugin.ssdAnswers(false));
        auto identifies = ssd.identifies;
        ssd.sleep();
        assert(plugin.ssdAnswers(true) && ssd.identifies == identifies);                     // asleep: not asked
        ssd.wake();
        ssd.rejectIdentify = true;
        assert(!plugin.ssdAnswers(true) && plugin.ssdAnswers(false));
    }
    {   // Known from the start
        atomic_store(&plugin.onAC, 1);
        Samsung ssd;
        ssd.setUp();
        assert(ssd.at(0) == toPS3 && !ssd.at(3) && ssd.sets == 1 && !ssd.retryPending());
    }
    {   // The plug is pulled while the SSD is being set up, before its worker exists
        atomic_store(&plugin.onAC, 1);
        Samsung ssd;
        ssd.onSet = [&plugin] { plugin.setPower(0); };
        ssd.setUp();
        ssd.onSet = nullptr;
        assert(ssd.retryPending());
        runPending();
        assert(ssd.at(3) == toPS4);
    }
    {   // A property decides, not the profile. The fallback "never deeper than PS3" works on both power sources.
        atomic_store(&plugin.onAC, 0);
        Samsung ssd;
        ssd.parent["ps-max-latency-us"] = 5000;
        ssd.setUp();
        assert(ssd.at(0) == toPS3 && !ssd.at(3) && !plugin.watches && ssd.entry.ac_latency_us == UINT64_MAX);
    }
    {   // APST switched off by the property stays off on the adapter too
        atomic_store(&plugin.onAC, 1);
        Samsung ssd;
        ssd.parent["ps-max-latency-us"] = 0;
        ssd.setUp();
        assert(!ssd.enabled && ssd.at(0) == 0);
    }
    {   // A drive with the same number whose every low-power state is slow: the profile must not switch APST off
        atomic_store(&plugin.onAC, 1);
        Samsung ssd;
        reinterpret_cast<NVMe::nvme_id_ctrl*>(ssd.idPage.data())->psd[3].exit_lat = 6000;
        ssd.setUp();
        assert(ssd.enabled && ssd.at(0) == (2000U << 8 | 3U << 3) && ssd.entry.ac_latency_us == UINT64_MAX);
    }
    {   // Any other SSD: what plain NVMeFix would do
        atomic_store(&plugin.onAC, 1);
        Samsung ssd(0xa80a);
        ssd.setUp();
        assert(ssd.at(0) == toPS3 && ssd.at(3) == (500U << 8 | 4U << 3) && !plugin.watches && !ssd.entry.profile);
        assert(ssd.status().find("other SSD") != std::string::npos);
        ssd.rejectIdentify = true;
        assert(plugin.ssdAnswers(true));
    }
    {   // Identify fails: hands off, and the guard hears about it
        Samsung ssd;
        ssd.rejectIdentify = true;
        ssd.setUp();
        assert(!ssd.sets && !ssd.entry.pm && ssd.entry.retryIdentify && !plugin.ssdAnswers(true));
        assert(ssd.status().find("left alone") != std::string::npos);
    }
    {   // The members of Apple's request don't fit: no command at all
        Samsung ssd;
        plugin.layoutOk = false;
        ssd.setUp();
        plugin.layoutOk = true;
        assert(!ssd.identifies && !ssd.sets && !ssd.entry.pm);
    }
    {   // Sleep freezes the queue under a command of ours: the wake releases it, both finish, nothing is lost
        atomic_store(&plugin.onAC, 0);
        Samsung ssd;
        ssd.setUp();
        ssd.hang = true;
        plugin.setPower(1);
        std::thread worker([] { runPending(); });
        while (!ssd.waiting) std::this_thread::yield();
        ssd.proxy()->powerStateWillChangeTo(0, 0, &ssd);        // must not wait for the worker
        assert(ssd.status().find("busy") != std::string::npos); // neither must the status line
        ssd.hang = false;                                       // Apple's driver unfreezes first, then tells us
        ssd.wake();
        worker.join();
        drainPending();
        assert(ssd.entry.apstConfirmed && !ssd.at(3) && ssd.entry.appliedLimitUs == 5000);
    }
    for (UInt32 message : {kIOMessageSystemWillPowerOff, kIOMessageSystemWillRestart}) {
        // Shutdown with work of ours running and more waiting: nothing reaches the SSD after macOS was told it is quiet
        atomic_store(&plugin.onAC, 0);
        Samsung ssd;
        ssd.setUp();
        assert(plugin.shuttingDown(&plugin, nullptr, kIOMessageSystemWillSleep, nullptr, nullptr, 0) == kIOReturnUnsupported && !atomic_load(&plugin.closing));
        ssd.hang = true;
        plugin.setPower(1);
        std::thread worker([] { runPending(); });
        while (!ssd.waiting) std::this_thread::yield();
        std::thread release([&ssd] { std::this_thread::sleep_for(std::chrono::milliseconds(5)); ssd.hang = false; });
        unsigned shutdowns = Guard::shutdowns;
        assert(plugin.shuttingDown(&plugin, nullptr, message, nullptr, nullptr, 0) == kIOReturnSuccess);
        ssd.shutDown = true;                                    // Apple's driver shuts the SSD down now
        assert(Guard::shutdowns == shutdowns + 1);
        plugin.setPower(0);
        ssd.proxy()->scheduleRetry(0, ssd.entry.generation);
        worker.join(); release.join();
        drainPending();
        assert(!plugin.lateCommands);
        assert(plugin.ssdAnswers(true));                        // the 3 minutes end now: our own refusal is not the SSD's fault
        assert(!plugin.lateCommands);
        atomic_store(&plugin.closing, false);
    }
    {   // A command that never ends does not hold up the shutdown for more than two seconds
        Samsung ssd;
        ssd.setUp();
        IOLockLock(ssd.entry.lck);
        slept = 0;
        plugin.shuttingDown(&plugin, nullptr, kIOMessageSystemWillPowerOff, nullptr, nullptr, 0);
        assert(slept == 2000 && !plugin.ssdAnswers(false));
        IOLockUnlock(ssd.entry.lck);
        atomic_store(&plugin.closing, false);
    }
    atomic_store(&plugin.solvedSymbols, false);
    assert(plugin.ssdAnswers(true));
    atomic_store(&plugin.solvedSymbols, true);
    atomic_store(&plugin.onAC, -1);
}

int main() {
    auto& plugin = NVMeFixPlugin::globalPlugin();
    {
        Drive drive;
        drive.start();
        assert(drive.subscribed && drive.published == 1 && !drive.entry.activePM);
        assert(drive.table.entries[0] == (200U << 8 | 3U << 3));
        assert(drive.table.entries[4] == (10050U << 8 | 5U << 3));
        auto acquisitions = plugin.lck->acquisitions;
        drive.tickle();
        assert(acquisitions == plugin.lck->acquisitions && !drive.proxy()->registrations);

        drive.entry.ps_max_latency_us = 2499;
        drive.wake();
        assert(drive.sets == 2 && drive.published == 0 && !drive.enabled && drive.entry.activePM);
        for (auto word : drive.table.entries) assert(word == 0);
        drive.tickle();
        assert(drive.proxy()->tickles == 1);
        drive.proxy()->setPowerState(1, drive.proxy()); // IOKit ordinal 1 maps to NVMe PS2.
        assert(drive.manualPS == 2);
        drive.entry.ps_max_latency_us = 10000;
        drive.rejectPS = true;
        drive.wake();
        assert(drive.enabled && drive.entry.restorePS0 && !drive.entry.activePM);
        assert(!drive.proxy()->timer && !drive.proxy()->deviceRequest && !drive.proxy()->driverRequest);
        drive.rejectPS = false;
        drive.wake();
        assert(drive.manualPS == 0 && !drive.entry.restorePS0 && drive.table.entries[4] == 0);
        drive.proxy()->setPowerState(1, drive.proxy());
        assert(drive.manualPS == 0);

        drive.rejectSet = true;
        drive.wake(); // Rejected Set can leave the previous APST configuration active.
        assert(drive.published == 1 && !drive.entry.activePM);
        drive.rejectGet = true;
        drive.wake();
        assert(drive.published == -1 && !drive.entry.activePM);
        drive.enabled = drive.rejectGet = false;
        drive.proxy()->rejectTimer = true;
        drive.wake();
        assert(drive.published == 0 && !drive.entry.activePM && !drive.proxy()->driverRequest);
        drive.proxy()->rejectTimer = false;
        drive.wake();
        drive.wake();
        assert(drive.entry.activePM && drive.proxy()->registrations == 1 && plugin.activePMControllers == 1);
        {
            Drive second;
            second.rejectSet = true; // Transient failure at boot, firmware APST is off.
            second.start();
            assert(second.subscribed && second.entry.activePM && plugin.activePMControllers == 2);
            second.rejectSet = false;
            second.wake();
            assert(second.enabled && !second.entry.activePM && plugin.activePMControllers == 1);
            second.tickle();
            assert(second.proxy()->tickles == 0);
            second.entry.ps_max_latency_us = 0;
            second.wake();
            assert(second.entry.activePM && plugin.activePMControllers == 2);
        }
        assert(plugin.activePMControllers == 1);
        drive.rejectSet = false;
        drive.wake();
        assert(plugin.activePMControllers == 0);
        acquisitions = plugin.lck->acquisitions;
        drive.tickle();
        assert(acquisitions == plugin.lck->acquisitions);
    }
    {
        Drive drive;
        drive.rejectGet = drive.rejectSet = true;
        drive.start();
        assert(drive.subscribed && drive.published == -1 && !drive.entry.activePM);
        drive.rejectGet = drive.rejectSet = false;
        drive.wake();
        assert(drive.published == 1 && !drive.entry.activePM);
    }
    {
        Drive drive;
        drive.id->apsta = 0;
        drive.start();
        assert(!drive.subscribed && !drive.sets && !drive.gets && drive.entry.activePM);
        IOLockLock(drive.entry.lck);
        std::thread contended([&drive]{ drive.tickle(); });
        contended.join();
        IOLockUnlock(drive.entry.lck);
        assert(drive.proxy()->tickles == 0);
    }
    {
        Drive drive;
        drive.start();
        drive.rejectSet = true;
        drive.enabled = false; // The reset lost APST and reprogramming fails.
        drive.wake();
        assert(drive.published == 0 && drive.entry.activePM && drive.proxy()->registrations == 1);
        drive.rejectGet = true;
        drive.wake();
        assert(drive.published == -1 && !drive.entry.activePM && !drive.proxy()->timer);
        drive.entry.quirks = NVMe::NVME_QUIRK_NO_APST;
        drive.rejectSet = drive.rejectGet = false;
        drive.wake();
        assert(drive.published == 0 && drive.entry.activePM && drive.proxy()->registrations == 1);

        // A tickle already in flight may finish as the registry removes the drive.
        atomic_bool running = false, stop = false;
        std::thread io([&] {
            do {
                drive.tickle();
                atomic_store(&running, true);
            } while (!atomic_load(&stop));
        });
        while (!atomic_load(&running)) std::this_thread::yield();
        plugin.terminatedNotificationHandler(&plugin, nullptr, &drive, nullptr);
        atomic_store(&stop, true);
        io.join();
        assert(plugin.activePMControllers == 0);
        drainPending(); // A queued policy retry holds the proxy until it sees the removal.
        assert(drive.references == 1);
    }
    {
        // A transient Set failure is retried at once; a readback that differs schedules a retry.
        Drive drive;
        drive.failSets = 1;
        drive.start();
        assert(drive.sets == 2 && drive.enabled && drive.requested && drive.entry.apstConfirmed && !drive.retryPending());
        drive.corruptReadback = true;
        drive.wake();
        assert(drive.published == 1 && !drive.entry.apstConfirmed && drive.retryPending() && drive.retryDelay() == 1000);
        drive.corruptReadback = false;
        runPending();
        assert(drive.entry.apstConfirmed && !drive.retryPending() && drive.entry.apstRetries == 0);

        // Retries back off and stop after three attempts for one generation.
        drive.rejectSet = true;
        drive.wake();
        for (uint64_t delay : {1000u, 5000u, 30000u}) {
            assert(drive.retryPending() && drive.retryDelay() == delay);
            runPending();
        }
        assert(!drive.retryPending() && !drive.entry.apstConfirmed);
        drive.rejectSet = false;
        auto sets = drive.sets;
        drive.wake(); // A new generation retries again.
        assert(drive.entry.apstConfirmed && drive.sets == sets + 1 && drive.enabled);

        // Work scheduled for an older generation is dropped.
        drive.proxy()->scheduleRetry(0, drive.entry.generation - 1);
        sets = drive.sets;
        runPending();
        assert(drive.sets == sets);
    }
    {
        // A non-operational state without latencies still waits the 100 ms minimum.
        Drive drive;
        drive.id->psd[3].exit_lat = drive.id->psd[3].entry_lat = 0;
        drive.start();
        assert(drive.table.entries[0] == (100U << 8 | 3U << 3));
        assert(drive.table.entries[3] == (800U << 8 | 4U << 3));
    }
    {
        Drive drive;
        drive.id->apsta = 0;
        drive.start();
        assert(drive.entry.activePM);
        // A contended setPowerState is finished and acknowledged by the worker.
        IOLockLock(drive.entry.lck);
        assert(drive.proxy()->setPowerState(1, drive.proxy()) == NVMeFixPlugin::PM::deferredAckUs);
        // A tickle that found the entry locked is replayed on release.
        std::thread io([&drive] { drive.tickle(); });
        io.join();
        assert(drive.proxy()->tickles == 0 && atomic_load(&drive.entry.tickleMissed));
        plugin.releaseEntry(drive.entry);
        assert(drive.proxy()->tickles == 1 && !atomic_load(&drive.entry.tickleMissed));
        assert(drive.manualPS == 0 && !drive.proxy()->acks);
        runPending();
        assert(drive.manualPS == 2 && drive.proxy()->acks == 1 && drive.entry.lastPS == 2);

        // The power state fell back to PS0 behind the host: a controller reset.
        drive.manualPS = 0;
        auto generation = drive.entry.generation;
        assert(drive.proxy()->setPowerState(2, drive.proxy()) == kIOPMAckImplied);
        assert(drive.entry.generation == generation + 1 && drive.resetGeneration == generation + 1);
        assert(drive.manualPS == 1 && drive.retryPending() && drive.retryDelay() == 0);
        runPending();
        assert(drive.entry.activePM && drive.entry.apstConfirmed);
    }
    {
        // The latency limit follows the power source when an override exists.
        Drive drive;
        drive.entry.ac_latency_us = 10000;
        drive.entry.battery_latency_us = 2499;
        atomic_store(&plugin.onAC, 0);
        drive.start();
        assert(!drive.enabled && drive.entry.activePM);
        atomic_store(&plugin.onAC, 1);
        drive.wake();
        assert(drive.enabled && !drive.entry.activePM && drive.table.entries[4] == 0);
        atomic_store(&plugin.onAC, -1);
        drive.wake();
        assert(drive.enabled && drive.table.entries[4] == (10050U << 8 | 5U << 3));
    }
    {
        // A new latency limit gets its own retries after the earlier ones ran out.
        Drive drive;
        drive.rejectSet = true;
        drive.start();
        while (drive.retryPending()) runPending();
        assert(drive.entry.apstRetries == NVMeFixPlugin::PM::maxRetries);
        drive.proxy()->scheduleNewLimit(drive.entry.generation);
        runPending();
        assert(drive.retryPending() && drive.retryDelay() == 1000 && drive.entry.apstRetries == 1);
    }
    {
        // Without the root domain no proxy is created.
        Drive drive;
        rootAvailable = false;
        assert(!plugin.PM.init(drive.entry, drive.id, plugin.applyAPST(drive.entry, drive.id)));
        assert(!drive.entry.pm && !drive.subscribed);
        rootAvailable = true;
    }
    {
        // Without the activityTickle hook active PM would lower the power state under I/O.
        Drive drive;
        drive.id->apsta = 0;
        plugin.tickleHooked = false;
        drive.start();
        assert(!drive.entry.activePM && !drive.proxy()->registrations);
        plugin.tickleHooked = true;
    }
    samsungTests(plugin);
    assert(plugin.activePMControllers == 0 && plugin.controllers.empty() && threadCalls.empty());
    puts("power policy, shutdown and status: passed");
}
