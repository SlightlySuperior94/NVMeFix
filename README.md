NVMeFix
=======

[![Build Status](https://github.com/acidanthera/NVMeFix/actions/workflows/main.yml/badge.svg?branch=master)](https://github.com/acidanthera/NVMeFix/actions) [![Scan Status](https://scan.coverity.com/projects/22192/badge.svg?flat=1)](https://scan.coverity.com/projects/22192)

***NOTE***: NVMeFix supports up to macOS 26, some features might not be available on newer versions as of now, like the timeout panic fix.

NVMeFix is a set of patches for the Apple NVMe storage driver, IONVMeFamily.
Its goal is to improve compatibility with non-Apple SSDs. It may be used both on Apple and non-Apple
computers.

In this fork: a gentler setup for the Samsung 970 family
--------------------------------------------------------

This is acidanthera's NVMeFix with changes for the Samsung 970 EVO, 970 EVO Plus, 970 PRO and PM981
(PCI ID `144d:a808`). Other SSDs keep the usual NVMeFix settings.

- **Fewer short stalls.** The deepest sleep of these drives (PS4) takes 8 ms to wake up from and saves 60 mW over
  the one before it. On the charger it is left out. On battery the SSD enters it only after 2 seconds of quiet.
- **The settings hold.** Power settings that fail are sent again, also after a wake.
- **A calmer shutdown and wake.** NVMeFix sends nothing more to the SSD once macOS shuts down, and a controller that doesn't start
  at a wake gets a second try, where macOS itself would panic.
- **A way back.** If a start doesn't finish, the next one runs with Apple's driver alone. After two failed starts it stays
  off until you run `sudo nvram -d nvmefix-guard`. This needs working NVRAM: without it, the kext stays off.
- **A status line.** `ioreg -rc NVMeFix` shows what is on and what has failed.

**Tested on:** Dell XPS 15 9550 with a 970 EVO Plus 500 GB (firmware 2B2QEXM7), macOS 26.7.4 and 26.7.5, in daily use since
24 December 2026, with sleep and hibernation: no read or write errors, no failed settings.

**Not tested yet:** the second try at a wake never had to run on the laptop, only in the tests with a simulated SSD
(`python3 tests/run.py`). The other drives in the list have the same controller, but nobody has tried them. The version that ran on the laptop
had another name for the NVRAM variable; every source file compiles, but the Xcode project hasn't been built in Xcode yet.

**To use it,** build it like NVMeFix: open `NVMeFix.xcodeproj` with a debug [Lilu](https://github.com/acidanthera/Lilu) and
[MacKernelSDK](https://github.com/acidanthera/MacKernelSDK) in the project folder. Then replace your NVMeFix.kext with it, and don't load both.
Your own limits still win: `ps-max-latency-us`, `ps-max-latency-us-ac` and `ps-max-latency-us-battery`.

Much of this stands on [amane1234's fork](https://github.com/amane1234/NVMeFix), which has more features by now, such as support for SSDs
without DRAM. If you have a different SSD, look there first.

If you try it, please open an [issue](../../issues) and say which laptop, SSD and macOS version it worked on, or didn't.
The changes were written with the help of Claude (an AI). License and credits are those of NVMeFix.

What NVMeFix does
-----------------

The following features are implemented:

- Autonomous Power State Transition to reduce idle power consumption of the controller.
- Host-driver active power state management.
- Workaround for timeout panics on certain controllers (VMware, Samsung PM981).

Other incompatibilities with third-party SSDs may be addressed provided enough information is
submitted to our [bugtracker](https://github.com/acidanthera/bugtracker).

Unfortunately, some issues cannot be fixed purely by a kernel-side driver. For example, MacBookPro
11,1 EFI includes an old version of NVMHCI DXE driver that causes a hang when resuming from
hibernation with full disk encryption on.

Installation
------------

NVMeFix requires at least Lilu 1.4.1 and at least 10.14 system version. It may be compatible with
older systems, but has not been tested.

It may be installed to `/Library/Extensions` on 10.15 and earlier, or injected by the bootloader on all versions.

Configuration
-------------

`-nvmefdbg` enables detailed logging for `DEBUG` build.

`-nvmefoff` disables the kext.

`-nvmefaspm` forces ASPM L1 on all the devices. This argument is recommended exclusively for testing purposes,
as for daily usage one could inject `pci-aspm-default` device property with `<02 00 00 00>` value into the SSD devices and bridge devices they are connected to onboard.
Updated values will be visible as `pci-aspm-custom` in the affected devices.

Some SSDs misbehave when APST is on. NVMeFix attempts to detect broken motherboard and SSD
combinations and work around them. Motherboard is detected via IORegistry keys injected by Clover,
or NVRAM variables provided by OpenCore.

APST table entries specify minimum idle latency for the transition to occur. Maximum acceptable
latency is 100000 microseconds, and may be overriden via little-endian 8-byte property
`ps-max-latency-us` of parent PCI device (e.g.
`IOService:/AppleACPIPlatformExpert/PCI0@0/AppleACPIPCI/RP06@1C,5/IOPP/SSD0@0`). If set to 0, APST
will be disabled completely.

Diagnostics
-----------

`RELEASE` build will only log high-level information about failures.

`DEBUG` build will additionally log used power states, detailed error messages, and attempt to
fetch APST status and table from the controller.

APST enable status is posted to the IONVMeController IORegistry entry `apst` key.

If active power management initialisation is successful, an `NVMePMProxy` entry will be created
in the IOPower IORegistry plane with IOPowerManagement dictionary.

Information about power states supported by the controller may be obtained e.g. using `smartmontools`.
For example, in the following output the controller reports 5 states, where the former three
high-power states will be used by NVMeFix for active power management, and the latter two may be
used for APST depending on `ps-max-latency-us`.

    Supported Power States
    St Op     Max   Active     Idle   RL RT WL WT  Ent_Lat  Ex_Lat
     0 +     9.00W       -        -    0  0  0  0        0       0
     1 +     4.60W       -        -    1  1  1  1        0       0
     2 +     3.80W       -        -    2  2  2  2        0       0
     3 -   0.0450W       -        -    3  3  3  3     2000    2000
     4 -   0.0040W       -        -    4  4  4  4     6000    8000

IONVMeFamily supports the following debug flag bitfield, which are passed either via `nvme` bootarg
or `debug.NVMe` sysctl:

    1: Log some events via kprintf
    2: Detailed event trace via kernel_debug with 0x61500xx debugid
    4: PRP-related event trace via kernel_debug with 0x61540xx debugid
    8: Force disable LPSR for Apple controllers
    16: Perform only PCI initialisation of NVMe controller
    32: Ignore initialisation errors
    128: Disable LPSR for Apple controllers
    512: Disable Unmap feature for IONVMeBlockStorageDevice

IONVMeFamily supports the following additional bootargs:

    nand-io-timeoutms: Timeout for NVMe requests in ms, 35 s by default
    enable-IO-log: Issue CORE_DEBUG_ENABLE_IOLOG ASP command (for Apple controllers)
