"""Record changes in the Skyrim 1.6.1170 engine render counter as raw QPC ticks."""

import argparse
import csv
import ctypes
from ctypes import wintypes
from pathlib import Path
import struct
import time

from verify_call_sites import CheckFailed, read_address_library


ADDRESS_LIBRARY = Path(r"G:\TAKEALOOK\mods\Address Library for SKSE Plugins\SKSE\Plugins\versionlib-1-6-1170-0.bin")
RENDER_STATE_ID = 411479
FRAME_OFFSET = 0x4C


def frame_counter_rva(path):
    with path.open("rb") as stream:
        _, major, minor, patch, build = struct.unpack("<5i", stream.read(20))
    if (major, minor, patch, build) != (1, 6, 1170, 0):
        raise ValueError(f"{path}: expected a Skyrim 1.6.1170.0 Address Library")
    offsets = read_address_library(path)
    if not offsets.get(RENDER_STATE_ID):
        raise ValueError(f"{path}: missing Address Library ID {RENDER_STATE_ID}")
    return offsets[RENDER_STATE_ID] + FRAME_OFFSET


def poll(pid, address, output):
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
    kernel.OpenProcess.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = (wintypes.HANDLE,)
    kernel.WaitForSingleObject.argtypes = (wintypes.HANDLE, wintypes.DWORD)
    kernel.WaitForSingleObject.restype = wintypes.DWORD
    kernel.ReadProcessMemory.argtypes = (
        wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)
    )
    kernel.QueryPerformanceCounter.argtypes = (ctypes.POINTER(ctypes.c_longlong),)

    # SYNCHRONIZE lets a failed read distinguish process exit from a bad address.
    handle = kernel.OpenProcess(0x100000 | 0x0010, False, pid)
    if not handle:
        error = ctypes.get_last_error()
        if error == 87:  # ERROR_INVALID_PARAMETER: the PID already exited.
            return
        raise ctypes.WinError(error)
    try:
        value = ctypes.c_uint32()
        count = ctypes.c_size_t()
        ticks = ctypes.c_longlong()
        previous = None
        with output.open("w", newline="", encoding="utf-8", buffering=1) as stream:
            writer = csv.writer(stream)
            writer.writerow(("qpc", "frame"))
            while True:
                if not kernel.ReadProcessMemory(handle, address, ctypes.byref(value), 4, ctypes.byref(count)):
                    error = ctypes.get_last_error()
                    # The memory of an exiting process is torn down before the process is signalled.
                    # With the many GB Skyrim uses that takes longer than a moment.
                    if kernel.WaitForSingleObject(handle, 15000) == 0:
                        return
                    raise ctypes.WinError(error)
                if count.value != 4:
                    raise ValueError(f"short read of frame counter at 0x{address:X}")
                if value.value != previous:
                    if not kernel.QueryPerformanceCounter(ctypes.byref(ticks)):
                        raise ctypes.WinError(ctypes.get_last_error())
                    writer.writerow((ticks.value, value.value))
                    previous = value.value
                time.sleep(0.0015)
    finally:
        kernel.CloseHandle(handle)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pid", type=int, nargs="?")
    parser.add_argument("base", type=lambda value: int(value, 16), nargs="?", help="hex base address of SkyrimSE.exe")
    parser.add_argument("output", type=Path, nargs="?")
    parser.add_argument("--address-library", type=Path, default=ADDRESS_LIBRARY)
    parser.add_argument("--resolve", action="store_true", help="print the counter RVA without opening a process")
    args = parser.parse_args()
    if args.resolve:
        if args.pid is not None:
            parser.error("--resolve takes no positional arguments")
    elif args.output is None or args.pid <= 0 or args.base < 0:
        parser.error("expected a positive PID, a hex base address and an output CSV")
    try:
        rva = frame_counter_rva(args.address_library)
        if args.resolve:
            print(f"ID {RENDER_STATE_ID} + 0x{FRAME_OFFSET:X}: counter RVA 0x{rva:X}")
        else:
            poll(args.pid, args.base + rva, args.output)
    except (OSError, ValueError, CheckFailed, struct.error, IndexError, ZeroDivisionError) as error:
        parser.exit(1, f"frame counter: {error}\n")


if __name__ == "__main__":
    main()
