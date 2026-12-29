"""Runs a program without ever letting it use up the memory of the PC, so that the other programs keep running.

Windows closes programs when its memory limit (memory + page file) is reached, and video memory counts towards it.
Two safeguards: a job limit, so the program's own requests fail first, and a watch on what the whole PC has left.

  python memory_guard.py <GB it needs> <program> [arguments]     ends with 98: too little memory to start; 99: stopped
"""
import ctypes as C
import subprocess
import sys
import time
from ctypes import wintypes as W

GB = 1 << 30
KEEP = 3.5  # GB always left for the rest of the PC
lowest = 0.0  # GB the PC had left at the worst moment of the last run


class _Perf(C.Structure):
    _fields_ = [("cb", W.DWORD)] + [(n, C.c_size_t) for n in (
        "total", "limit", "peak", "ram", "ram_free", "cache", "kernel", "paged", "nonpaged", "page")] + [
        (n, W.DWORD) for n in ("handles", "processes", "threads")]


class _Basic(C.Structure):
    _fields_ = [("process_time", C.c_int64), ("job_time", C.c_int64), ("flags", W.DWORD), ("min_set", C.c_size_t),
                ("max_set", C.c_size_t), ("processes", W.DWORD), ("affinity", C.c_size_t), ("priority", W.DWORD),
                ("scheduling", W.DWORD)]


class _Limits(C.Structure):
    _fields_ = [("basic", _Basic), ("io", C.c_uint64 * 6), ("process", C.c_size_t), ("job", C.c_size_t),
                ("peak_process", C.c_size_t), ("peak_job", C.c_size_t)]


_k = C.WinDLL("kernel32", use_last_error=True)
_k.CreateJobObjectW.restype = W.HANDLE
_k.CreateJobObjectW.argtypes = [C.c_void_p, W.LPCWSTR]
_k.SetInformationJobObject.argtypes = [W.HANDLE, C.c_int, C.c_void_p, W.DWORD]
_k.AssignProcessToJobObject.argtypes = [W.HANDLE, W.HANDLE]
_k.TerminateJobObject.argtypes = [W.HANDLE, W.UINT]
_k.CloseHandle.argtypes = [W.HANDLE]


def free_gb():
    p = _Perf(cb=C.sizeof(_Perf))
    _k.K32GetPerformanceInfo(C.byref(p), p.cb)
    return (p.limit - p.total) * p.page / GB


def room(need=0):
    """GB that a program could be given now; waits a little for `need`, as one that has just ended gives back later."""
    end = time.time() + 90
    while (gb := free_gb() - KEEP) < need and time.time() < end:
        time.sleep(2)
    return gb


def run(cmd, need=4, **values):
    """Like subprocess.run(cmd).returncode. None: less than `need` GB could be given to it, so it was not started."""
    global lowest
    gb = room(need)
    if gb < need:
        return None
    lowest = free_gb()
    limits = _Limits(job=int(gb * GB))
    limits.basic.flags = 0x200 | 0x2000  # limit for the whole job; it ends with this program
    job = _k.CreateJobObjectW(None, None)
    try:
        if not _k.SetInformationJobObject(job, 9, C.byref(limits), C.sizeof(limits)):
            raise C.WinError(C.get_last_error())
        p = subprocess.Popen(cmd, creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS, **values)
        if not _k.AssignProcessToJobObject(job, int(p._handle)):
            p.kill()
            raise C.WinError(C.get_last_error())
        while p.poll() is None:
            free = free_gb()
            lowest = min(lowest, free)
            if free < KEEP - 1.5:
                _k.TerminateJobObject(job, 99)
            time.sleep(.1)
        return p.returncode
    finally:
        _k.CloseHandle(job)


if __name__ == "__main__":
    needed = float(sys.argv[1])
    missing = needed + KEEP - free_gb()
    if missing > 0:
        print(f"Waiting up to 90 seconds for {missing:.1f} GB more free memory: please close other programs.", flush=True)
    code = run(sys.argv[2:], need=needed)
    sys.exit(98 if code is None else code)
