#!/usr/bin/env python3
import os
import struct
import sys


UINT32_MAX = 0xFFFFFFFF


def _cpu_count() -> int:
    process_cpu_count = getattr(os, "process_cpu_count", None)
    if callable(process_cpu_count):
        count = process_cpu_count()
    else:
        count = os.cpu_count()
    return max(1, int(count or 1))


def _worker_count() -> int:
    value = os.environ.get("CALC_DATA_WORKERS")
    if value is None or value == "":
        return _cpu_count()
    try:
        count = int(value)
    except ValueError as exc:
        raise ValueError("CALC_DATA_WORKERS must be an integer") from exc
    if count < 1:
        raise ValueError("CALC_DATA_WORKERS must be positive")
    return count


def _calculate_with_extension(path: str, workers: int):
    import calc_fast

    path_bytes = os.fsencode(path)
    partials = calc_fast.calculate(path_bytes, workers)

    total = 0
    minimum = UINT32_MAX
    maximum = 0

    for hi, lo, part_min, part_max in partials:
        total += (int(hi) << 64) + int(lo)
        if part_min < minimum:
            minimum = part_min
        if part_max > maximum:
            maximum = part_max

    return total, minimum, maximum


def _calculate_python_fallback(path: str):
    size = os.path.getsize(path)
    if size == 0:
        raise ValueError("input file is empty")
    if size % 4 != 0:
        raise ValueError("input file size must be a multiple of 4 bytes")

    total = 0
    minimum = UINT32_MAX
    maximum = 0
    carry = b""
    chunk_size = 8 * 1024 * 1024

    with open(path, "rb", buffering=0) as file_obj:
        while True:
            chunk = file_obj.read(chunk_size)
            if not chunk:
                break
            if carry:
                chunk = carry + chunk
                carry = b""

            usable = len(chunk) & ~3
            if usable != len(chunk):
                carry = chunk[usable:]
                chunk = chunk[:usable]

            for (value,) in struct.iter_unpack(">I", chunk):
                total += value
                if value < minimum:
                    minimum = value
                if value > maximum:
                    maximum = value

    if carry:
        raise ValueError("input file size must be a multiple of 4 bytes")

    return total, minimum, maximum


def calculate(path: str):
    workers = _worker_count()
    try:
        return _calculate_with_extension(path, workers)
    except ModuleNotFoundError as exc:
        if exc.name != "calc_fast":
            raise
        return _calculate_python_fallback(path)


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print("usage: python3 calc_data.py <path_to_file>", file=sys.stderr)
        return 2

    try:
        total, minimum, maximum = calculate(argv[1])
    except Exception as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    print(f"sum={total}")
    print(f"min={minimum}")
    print(f"max={maximum}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
