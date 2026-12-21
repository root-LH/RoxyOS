#!/usr/bin/env python3
"""Apply a Kconfig fragment to a .config.

Usage: kconfig.py <.config> <fragment>

Each "CONFIG_X=value" or "# CONFIG_X is not set" line of the fragment
replaces the setting of CONFIG_X in .config (or is appended). Other lines
of the fragment (comments, blank lines) are ignored. Run "make oldconfig"
afterwards to settle dependent options.
"""

import re
import sys

SETTING = re.compile(r'^(?:(CONFIG_\w+)=.*|# (CONFIG_\w+) is not set)$')


def name_of(line):
    m = SETTING.match(line.strip())
    return (m.group(1) or m.group(2)) if m else None


def main():
    config_path, fragment_path = sys.argv[1:3]

    with open(fragment_path) as f:
        wanted = {}
        for line in f:
            name = name_of(line)
            if name:
                wanted[name] = line.strip()

    with open(config_path) as f:
        lines = f.read().splitlines()

    out = []
    for line in lines:
        name = name_of(line)
        out.append(wanted.pop(name) if name in wanted else line)

    out.extend(wanted.values())

    with open(config_path, 'w') as f:
        f.write('\n'.join(out) + '\n')


if __name__ == '__main__':
    main()
