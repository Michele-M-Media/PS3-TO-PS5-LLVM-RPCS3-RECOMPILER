"""Exercise the extracted production barriers with controlled CPU and GPU state."""

import argparse
from pathlib import Path
import subprocess
import tempfile


def between(text, first, last):
    start = text.index(first)
    return text[start:text.index(last, start)]


def render(source):
    emu = source / "rpcs3/Emu"
    vm = (emu / "Memory/vm.cpp").read_text(encoding="utf-8")
    header = (emu / "Memory/vm_snapshot.h").read_text(encoding="utf-8")
    cpu = (emu / "CPU/CPUThread.cpp").read_text(encoding="utf-8")
    vk = (emu / "RSX/VK/VKCommandStream.cpp").read_text(encoding="utf-8")
    fixture = Path(__file__).with_name("guest_snapshot_gate.cpp").read_text(encoding="utf-8")
    extracts = {
        "MAPPING_STAMPS": "1" if "struct guest_snapshot_stamp" in header else "0",
        "EXTRACTED_DECLARATIONS": header[header.index("namespace vm"):],
        "EXTRACTED_HOST_GATE": between(vm, "static shared_mutex s_guest_snapshot_host_mutex;",
                                       "\n\tstd::pair<bool, u64> try_reservation_update("),
        "EXTRACTED_VM_GATE": between(vm, "static guest_snapshot_result validate_guest_snapshot_ranges(",
                                     "\n\tu32 alloc("),
        "EXTRACTED_CPU_STATE": between(cpu, "static atomic_t<u64> s_guest_snapshot_request", "\n#endif"),
        "EXTRACTED_CPU_GATE": between(cpu, "vm::guest_snapshot_result vm::detail::try_with_guest_snapshot_cpus(", "\n#endif"),
        "EXTRACTED_CPU_PARK": between(cpu, "if (const u64 request = s_guest_snapshot_request.load();", "\n\t}") + "\n\t}",
        "EXTRACTED_VK_GATE": between(vk, "shared_mutex g_submit_mutex;", "\n\tusing queue_clock"),
    }
    if "static void notify_guest_snapshot(" in cpu:
        extracts["EXTRACTED_CPU_GATE"] = between(cpu, "static void notify_guest_snapshot(", "\n#endif")
        extracts["EXTRACTED_CPU_PARK"] = extracts["EXTRACTED_CPU_PARK"].replace("return true;", "continue;")
    else:
        extracts["EXTRACTED_CPU_PARK"] = between(cpu, "if (const u64 request = s_guest_snapshot_request.load();", "\n#endif")
    # The VM extracts start within platform #ifdefs. The fixture defines the same
    # platform, with test implementations only for the external services.
    extracts["EXTRACTED_HOST_GATE"] = "#ifdef __PROSPERO__\n" + extracts["EXTRACTED_HOST_GATE"]
    extracts["EXTRACTED_VM_GATE"] = "#ifdef __PROSPERO__\n" + extracts["EXTRACTED_VM_GATE"]
    for marker, body in extracts.items():
        fixture = fixture.replace(marker, body)
    return fixture


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    args = parser.parse_args()
    fixture = render(args.source)
    with tempfile.TemporaryDirectory(prefix="rpcs3-guest-snapshot-") as directory:
        cpp = Path(directory) / "gate.cpp"
        binary = cpp.with_suffix("")
        cpp.write_text(fixture, encoding="utf-8")
        subprocess.run(["g++", "-D__PROSPERO__", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-pthread", cpp, "-latomic", "-o", binary], check=True)
        return subprocess.run([binary], timeout=10, check=False).returncode


if __name__ == "__main__":
    raise SystemExit(main())
