#!/usr/bin/env python3
"""Runs the driver's own code on the host against simulated hardware. run.py [source dir]"""
import subprocess, sys, tempfile
from pathlib import Path
tests = Path(__file__).resolve().parent
src = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else tests.parent / "NVMeFix"
text = {n: (src / n).read_text() for n in ("NVMeFixPlugin.hpp", "nvme_pm.cpp", "nvme_apst.cpp", "NVMeFix.cpp")}
header, pm, apst, main = text["NVMeFixPlugin.hpp"], text["nvme_pm.cpp"], text["nvme_apst.cpp"], text["NVMeFix.cpp"]

def section(t, first, following):
    start = t.index(first)
    return t[start:t.index(following, start)]

def function(t, first):
    return section(t, first, "\n}\n") + "\n}\n"

with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    (work / "entry.inc").write_text(section(header, "enum class APSTState", "evector<ControllerEntry*>"))
    (work / "pm.inc").write_text(section(header, "struct PM {", "\n};\n"))
    (work / "methods.inc").write_text(
        apst[apst.index("uint64_t NVMeFixPlugin::latencyLimit"):]
        + section(pm, "bool NVMeFixPlugin::PM::init(", "OSDefineMetaClassAndStructors")
        + section(pm, "void NVMePMProxy::free()", "bool NVMeFixPlugin::PM::solveSymbols")
        + pm[pm.index("bool NVMeFixPlugin::PM::activityTickle"):]
        + "".join(function(main, f) for f in (
            "bool NVMeFixPlugin::terminatedNotificationHandler(", "NVMeFixPlugin::ControllerEntry* NVMeFixPlugin::entryForController",
            "void NVMeFixPlugin::handleController(", "void NVMeFixPlugin::useProfileLimit(", "bool NVMeFixPlugin::ssdAnswers(",
            "void NVMeFixPlugin::describe(", "IOReturn NVMeFixPlugin::shuttingDown(", "void NVMeFixPlugin::drain(",
            "void NVMeFixPlugin::powerSourceUpdated(")))
    (work / "init.inc").write_text(function(main, "void NVMeFixPlugin::init("))
    (work / "features.inc").write_text(function(main, "IOReturn NVMeFixPlugin::NVMeFeatures(") + function(main, "IOReturn NVMeFixPlugin::identify("))
    for name, flags in (("units", []), ("setup", []), ("features", []), ("policy", []), ("policy", ["-DDEBUG"])):
        binary = work / name
        for san in ("address,undefined", "thread"):
            subprocess.run(["g++", "-std=gnu++23", "-g", "-w", f"-fsanitize={san}", "-fno-sanitize-recover=all", *flags,
                            "-I", str(src), "-I", tmp, str(tests / f"{name}.cpp"), "-o", str(binary), "-lpthread"], check=True)
            print(f"[{san}{' debug' if flags else ''}] ", end="", flush=True)
            subprocess.run([str(binary)], check=True)
