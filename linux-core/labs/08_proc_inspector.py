#!/usr/bin/env python3
"""
Lab 08: /proc/<pid> Deep Inspector

Reads Linux kernel runtime views exposed under /proc/<pid> using pure Python
standard library: process identity, scheduling/context switches, memory usage
(RSS/PSS/Swap), VMA mappings overview, and open file descriptors.
"""

import os
import sys
from pathlib import Path
from typing import Dict, List


def read_text_safe(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except (PermissionError, FileNotFoundError, ProcessLookupError, OSError) as exc:
        return f"<unreadable: {exc}>"


def parse_kv_file(path: Path) -> Dict[str, str]:
    result: Dict[str, str] = {}
    content = read_text_safe(path)
    if content.startswith("<unreadable:"):
        return result
    for line in content.splitlines():
        if ":" in line:
            k, v = line.split(":", 1)
            result[k.strip()] = v.strip()
    return result


def parse_stat_times(proc_dir: Path) -> Dict[str, str]:
    content = read_text_safe(proc_dir / "stat")
    if content.startswith("<unreadable:"):
        return {}
    rparen = content.rfind(")")
    if rparen == -1:
        return {}
    rest = content[rparen + 2 :].split()
    # Fields after ')' start at index 0 -> field 3 (state)
    # utime is field 14 -> rest[11], stime is field 15 -> rest[12], num_threads -> rest[17]
    if len(rest) < 20:
        return {}
    clk_tck = os.sysconf(os.sysconf_names["SC_CLK_TCK"])
    utime_ticks = int(rest[11])
    stime_ticks = int(rest[12])
    return {
        "utime_ticks": str(utime_ticks),
        "stime_ticks": str(stime_ticks),
        "utime_sec": f"{utime_ticks / clk_tck:.3f}s",
        "stime_sec": f"{stime_ticks / clk_tck:.3f}s",
    }


def print_section(title: str) -> None:
    print(f"\n--- {title} ---")


def inspect_pid(pid: int) -> int:
    proc_dir = Path(f"/proc/{pid}")
    if not proc_dir.exists():
        print(f"Error: process PID {pid} does not exist ({proc_dir} missing).", file=sys.stderr)
        return 1

    status = parse_kv_file(proc_dir / "status")
    if not status:
        print(f"Error: cannot read {proc_dir / 'status'}", file=sys.stderr)
        return 1

    print(f"=== Lab 08: /proc/{pid} Kernel Inspector ===")

    # 1. Identity
    print_section("1. Process Identity (/proc/<pid>/status & cmdline)")
    cmdline_raw = read_text_safe(proc_dir / "cmdline")
    if not cmdline_raw.startswith("<unreadable:"):
        cmdline = cmdline_raw.replace("\x00", " ").strip() or "<kernel thread or empty>"
    else:
        cmdline = cmdline_raw
    print(f"  Cmdline : {cmdline}")
    for key in ("Name", "State", "Pid", "PPid", "Tgid", "Threads", "Uid", "Gid"):
        print(f"  {key:<8}: {status.get(key, 'N/A')}")

    # 2. CPU & Scheduling
    print_section("2. CPU Time & Context Switches (/proc/<pid>/stat & status)")
    stat_times = parse_stat_times(proc_dir)
    print(f"  utime (user)                : {stat_times.get('utime_sec', 'N/A')} ({stat_times.get('utime_ticks', '?')} ticks)")
    print(f"  stime (kernel)              : {stat_times.get('stime_sec', 'N/A')} ({stat_times.get('stime_ticks', '?')} ticks)")
    print(f"  voluntary_ctxt_switches     : {status.get('voluntary_ctxt_switches', 'N/A')}")
    print(f"  nonvoluntary_ctxt_switches  : {status.get('nonvoluntary_ctxt_switches', 'N/A')}")

    # 3. Memory
    print_section("3. Virtual & Physical Memory (/proc/<pid>/status & smaps_rollup)")
    for key in ("VmPeak", "VmSize", "VmRSS", "RssAnon", "RssFile", "RssShmem", "VmSwap"):
        print(f"  {key:<10}: {status.get(key, 'N/A')}")
    smaps = parse_kv_file(proc_dir / "smaps_rollup")
    if smaps:
        print(f"  {'Pss':<10}: {smaps.get('Pss', 'N/A')}")
        priv_clean = smaps.get("Private_Clean", "0 kB")
        priv_dirty = smaps.get("Private_Dirty", "0 kB")
        print(f"  {'Private':<10}: Clean={priv_clean}, Dirty={priv_dirty}")
    else:
        print("  Pss       : <unavailable or permission denied>")

    # 4. VMA Overview
    print_section("4. Virtual Memory Areas (/proc/<pid>/maps)")
    maps_text = read_text_safe(proc_dir / "maps")
    if maps_text.startswith("<unreadable:"):
        print(f"  {maps_text}")
    else:
        map_lines: List[str] = maps_text.splitlines()
        print(f"  Total VMA regions: {len(map_lines)}")
        interesting = [
            ln for ln in map_lines
            if any(tag in ln for tag in ("[heap]", "[stack]", "[vdso]", "[vvar]", "ld-linux"))
        ]
        preview = interesting[:8] if interesting else map_lines[:8]
        print("  Key VMA highlights:")
        for ln in preview:
            print(f"    {ln}")

    # 5. Open File Descriptors
    print_section("5. Open File Descriptors (/proc/<pid>/fd)")
    fd_dir = proc_dir / "fd"
    try:
        entries = sorted(os.listdir(fd_dir), key=lambda x: int(x) if x.isdigit() else 999999)
        print(f"  Open FD count: {len(entries)}")
        for name in entries[:15]:
            target = "<unreadable>"
            try:
                target = os.readlink(fd_dir / name)
            except OSError as exc:
                target = f"<error: {exc}>"
            print(f"    fd {name:<3} -> {target}")
        if len(entries) > 15:
            print(f"    ... ({len(entries) - 15} more fds omitted)")
    except (PermissionError, FileNotFoundError, OSError) as exc:
        print(f"  <cannot list {fd_dir}: {exc}>")

    print("\nInspection completed cleanly.")
    return 0


def main() -> int:
    if len(sys.argv) > 1:
        try:
            pid = int(sys.argv[1])
        except ValueError:
            print(f"Usage: {sys.argv[0]} [PID]", file=sys.stderr)
            return 2
    else:
        pid = os.getpid()
    return inspect_pid(pid)


if __name__ == "__main__":
    sys.exit(main())
