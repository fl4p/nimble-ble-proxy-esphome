#!/usr/bin/env python3
"""Fail the build unless the dashboard pairing gate's --wrap's are in effect.

Reads the Cross Reference Table of the link map (IDF links with --cref):

  __wrap_ble_sm_create_chan          libble_httpd.a(dash_sm_hook.c.obj)  <- defined
                                     libbt.a(ble_hs_conn.c.obj)          <- referenced
  __wrap_ble_gap_security_initiate   libble_httpd.a(dash_sm_hook.c.obj)
                                     lib...nimble-cpp.a(NimBLEDevice.cpp.obj)
  ble_sm_create_chan / ble_gap_security_initiate / ble_gap_pair_initiate
                                     called only by dash_sm_hook.c.obj

Without the first wrap a dashboard central could not pair at all (the
device would answer as KEYBOARD_ONLY) and Just Works pairings would reach
the bond store; without the others a central-side pairing start could read
the dashboard settings. On failure the ELF is deleted so a rebuild cannot
skip the check.
usage: check_sm_wrap.py <map> <elf>
"""
import os
import re
import sys

HOOK = 'dash_sm_hook.c.obj'
# wrapped symbol -> object that must reach it through the wrapper
WRAPS = {
    'ble_sm_create_chan': 'ble_hs_conn.c.obj',
    'ble_gap_security_initiate': 'NimBLEDevice.cpp.obj',
    'ble_gap_pair_initiate': None,
}


def cref(path):
    """{symbol: [defining file, referencing files...]} from the map's cref table."""
    table, sym, active = {}, None, False
    with open(path, errors='replace') as f:
        for line in f:
            if not active:
                active = line.startswith('Cross Reference Table')
                continue
            if not line.strip() or line.startswith('Symbol'):
                continue
            m = re.match(r'(\S+)\s+(\S.*)$', line.rstrip('\n'))
            if m and not line[0].isspace():
                sym = m.group(1)
                table[sym] = [m.group(2).strip()]
            elif sym and line[0].isspace():
                table[sym].append(line.strip())
    return table if active else None


def main():
    map_path, elf = sys.argv[1], sys.argv[2]
    problems = []
    t = cref(map_path)
    if t is None:
        problems.append(f'{map_path} has no Cross Reference Table (link without --cref?)')
    else:
        for sym, caller in WRAPS.items():
            wrap = t.get('__wrap_' + sym, [])
            if not wrap or HOOK not in wrap[0]:
                problems.append(f'__wrap_{sym} is not defined by {HOOK}')
            elif caller and not any(caller in r for r in wrap[1:]):
                problems.append(f'{caller} does not reference __wrap_{sym}: '
                                'the wrap is not in effect')
            real = t.get(sym, [])
            bypass = [r for r in real[1:] if HOOK not in r]
            if bypass:
                problems.append(f'{sym} is called without the wrapper from: '
                                + ', '.join(bypass))
    if problems:
        for p in problems:
            print(f'ble_httpd wrap check FAILED: {p}', file=sys.stderr)
        if os.path.exists(elf):
            os.unlink(elf)
        return 1
    print('ble_httpd: NimBLE SM wraps in effect')
    return 0


if __name__ == '__main__':
    sys.exit(main())
