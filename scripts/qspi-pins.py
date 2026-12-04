#!/usr/bin/env python3
"""Resolve a board's QSPI Arduino pin indices to physical nRF52 GPIOs.

Usage:
    qspi-pins.py <variant.h> <build-dir>

The build dir must contain `symbols` from `arm-none-eabi-nm -S` and
`app-flash.bin` from `arm-none-eabi-objcopy -O binary` for the app ELF.
Prints four pins (SCK, CS, IO0, IO1), or six when IO2 and IO3 are defined.
"""

from __future__ import annotations

import re
import struct
import sys
from pathlib import Path


def macro_value(header: str, name: str) -> int | None:
    match = re.search(rf'^#define\s+{name}\s+(.+)$', header, re.M)
    if match is None:
        return None
    expression = match.group(1).split('//', 1)[0].strip()
    if not re.fullmatch(r'[0-9+() ]+', expression):
        sys.exit(f'{name} is not a simple integer expression: {expression}')
    try:
        return int(eval(expression, {'__builtins__': {}}, {}))
    except Exception:
        sys.exit(f'{name} is not a simple integer expression: {expression}')


def symbol(lines: list[str], name: str) -> tuple[int, int]:
    for line in lines:
        fields = line.split()
        if len(fields) >= 3 and fields[-1] == name:
            size = int(fields[1], 16) if len(fields) >= 4 else 0
            return int(fields[0], 16), size
    sys.exit(f'missing symbol {name}')


def main() -> None:
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    header = Path(sys.argv[1]).read_text()
    directory = Path(sys.argv[2])
    lines = (directory / 'symbols').read_text().splitlines()
    app_base, _ = symbol(lines, '__app_base')
    address, size = symbol(lines, 'g_ADigitalPinMap')
    flash = (directory / 'app-flash.bin').read_bytes()
    offset = address - app_base
    if offset < 0 or offset + size > len(flash):
        sys.exit('g_ADigitalPinMap is outside the app image')

    pins: list[int] = []
    for name in ('SCK', 'CS', 'IO0', 'IO1'):
        index = macro_value(header, f'PIN_QSPI_{name}')
        if index is None:
            sys.exit(f'missing PIN_QSPI_{name}')
        if index * 4 + 4 > size:
            sys.exit(f'PIN_QSPI_{name} is outside g_ADigitalPinMap')
        pins.append(struct.unpack_from('<I', flash, offset + index * 4)[0])

    optional: list[int] | None = []
    for name in ('IO2', 'IO3'):
        index = macro_value(header, f'PIN_QSPI_{name}')
        if index is None:
            optional = None
            break
        if index * 4 + 4 > size:
            sys.exit(f'PIN_QSPI_{name} is outside g_ADigitalPinMap')
        optional.append(struct.unpack_from('<I', flash, offset + index * 4)[0])
    if optional is not None:
        pins += optional

    if len(set(pins)) != len(pins) or any(pin > 47 for pin in pins):
        sys.exit(f'invalid physical QSPI GPIOs: {pins}')
    print(*pins)


if __name__ == '__main__':
    main()
