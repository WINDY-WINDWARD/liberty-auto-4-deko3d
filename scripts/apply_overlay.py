#!/usr/bin/env python3
"""Apply the port overlay and remove upstream game-derived files."""
import argparse
import os
import shutil

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--repo', required=True)
    ap.add_argument('--upstream', required=True)
    ap.add_argument('--files-only', action='store_true', help='copy overlay files without applying deletions')
    a = ap.parse_args()
    repo = os.path.abspath(a.repo)
    up = os.path.abspath(a.upstream)
    deletions = os.path.join(repo, 'overlay-deletions.txt')
    removed = 0
    if not a.files_only:
        for line in open(deletions, encoding='utf-8'):
            rel = line.strip()
            if not rel or rel.startswith('#'):
                continue
            path = os.path.join(up, rel)
            if os.path.lexists(path):
                if os.path.isdir(path) and not os.path.islink(path):
                    shutil.rmtree(path)
                else:
                    os.unlink(path)
                removed += 1
    copied = 0
    overlay = os.path.join(repo, 'overlay')
    for base, dirs, files in os.walk(overlay):
        relbase = os.path.relpath(base, overlay)
        target_base = up if relbase == '.' else os.path.join(up, relbase)
        os.makedirs(target_base, exist_ok=True)
        for name in files:
            src = os.path.join(base, name)
            dst = os.path.join(target_base, name)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copy2(src, dst)
            copied += 1
    print(f'overlay: copied {copied} files, removed {removed} upstream paths')

if __name__ == '__main__':
    main()
