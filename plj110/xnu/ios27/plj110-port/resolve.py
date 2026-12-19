#!/usr/bin/env python3
"""Resolve one merge-file conflict block.

resolve.py FILE INDEX ours|theirs|both|theirs-first|text
  INDEX is 0-based among the remaining blocks; 'text' reads the replacement from stdin.
"""
import sys
from pathlib import Path

path, index, mode = Path(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
lines = path.read_text().splitlines(keepends=True)
blocks, i = [], 0
while i < len(lines):
    if lines[i].startswith('<<<<<<< 12377'):
        start = i
        mid = next(j for j in range(i, len(lines)) if lines[j].startswith('======='))
        end = next(j for j in range(mid, len(lines)) if lines[j].startswith('>>>>>>> plj110'))
        blocks.append((start, mid, end))
        i = end
    i += 1
start, mid, end = blocks[index]
ours, theirs = lines[start + 1:mid], lines[mid + 1:end]
new = {'ours': ours, 'theirs': theirs, 'both': ours + theirs,
       'theirs-first': theirs + ours}.get(mode)
if new is None:
    if mode != 'text':
        raise SystemExit('bad mode')
    text = sys.stdin.read()
    new = text.splitlines(keepends=True)
lines[start:end + 1] = new
path.write_text(''.join(lines))
print(f'{path}: {len(blocks) - 1} conflicts left')
